# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

import logging
import re
import time

import pytest
from mfd_connect.exceptions import RemoteProcessTimeoutExpired
from mfd_network_adapter import NetworkInterface
from mtl_engine.dma import DSA_DEVICE_ID, setup_host_dma
from mtl_engine.root_steps import as_root

logger = logging.getLogger(__name__)

# All nicctl shell calls must be bounded. The kernel sysfs writes done by
# mtl_nicctl.sh (sriov_numvfs, dpdk-devbind unbind) can block forever in
# pci_disable_sriov() / vfio_unregister_group_dev() if any process still
# holds /dev/vfio/<group> open. The timeouts below convert that infinite
# wait into a logged warning + escape-hatch (PCI remove/rescan).
_NICCTL_TIMEOUT = 30
_NICCTL_LONG_TIMEOUT = 60  # create_vf binds N VFs, allow more headroom
_VFIO_IDLE_TIMEOUT = 20  # how long to wait for VFIO group to be released
VFIO_DIR = "/dev/vfio"  # the node of each IOMMU group


class Nicctl:
    """Wrapper of mtl_nicctl.sh script from Media-Transport-Library."""

    tool_name = "mtl_nicctl.sh"

    def __init__(self, mtl_path: str, host):
        self.host = host
        self.connection = host.connection
        self.mtl_path = mtl_path
        self.nicctl = self._nicctl_path
        self._iommu_group_cache = {}
        self._vfio_granted = set()
        self._remote_user = ""

    @property
    def _nicctl_path(self) -> str:
        """Returns the path to the mtl_nicctl.sh script."""
        nicctl_path = getattr(self.host.topology.extra_info, "nicctl_path", None)
        if not nicctl_path:
            return str(self.connection.path(self.mtl_path, "script", self.tool_name))
        return str(self.connection.path(nicctl_path, self.tool_name))

    def _parse_vf_list(self, output: str) -> list:
        if "No VFs found" in output:
            return []
        # Match PCI addresses from both:
        # 1. list_vf output (bare PCI addresses, one per line)
        # 2. create_vf output ("Bind 0000:xx:yy.z(...) to vfio-pci success")
        vf_info_regex = r"(\d{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.\d+)"
        return re.findall(vf_info_regex, output)

    def vfio_list(self, pci_addr: str = "all") -> list:
        """Returns list of VFs created on host."""
        resp = self.connection.execute_command(
            f"{self.nicctl} list {pci_addr}", shell=True, timeout=_NICCTL_TIMEOUT
        )
        return self._parse_vf_list(resp.stdout)

    def create_vfs(
        self, pci_id: str, num_of_vfs: int = 6, trusted: bool = True
    ) -> list:
        """Create VFs on NIC, idempotently.

        If the PF already has at least ``num_of_vfs`` VFs bound to vfio-pci,
        return them without touching sysfs. This is the primary defence
        against the ``vfio_unregister_group_dev`` hang: a session that
        creates VFs once and reuses them across tests never triggers the
        kernel refcount race that the implicit ``echo 0 > sriov_numvfs``
        on re-creation would.

        :param pci_id: pci_id of the nic adapter
        :param num_of_vfs: minimum number of VFs required
        :param trusted: whether to create trusted VFs (default True)
        :return: list of VF PCI addresses (existing or freshly created)
        """
        existing = self.vfio_list(pci_id)
        if len(existing) >= num_of_vfs:
            logger.debug(
                "Reusing %d existing VFs on %s (requested %d)",
                len(existing),
                pci_id,
                num_of_vfs,
            )
            # VFs made before mtl_nicctl.sh set the RSS LUT have 16 queue pairs.
            # Not fatal: a VF left at 16 fails only the cases that need more,
            # with "fail to find free tx queue".
            try:
                res = self.connection.execute_command(
                    as_root(f"{self.nicctl} vf_rss_lut {pci_id}"),
                    shell=True,
                    timeout=_NICCTL_TIMEOUT,
                    expected_return_codes=None,
                )
                if res.return_code != 0:
                    logger.warning(
                        "mtl_nicctl.sh vf_rss_lut %s failed: %s",
                        pci_id,
                        (res.stderr or "").strip(),
                    )
            except RemoteProcessTimeoutExpired as e:
                logger.warning("mtl_nicctl.sh vf_rss_lut %s timed out (%s)", pci_id, e)
            self.grant_vfio_access(existing)
            return existing
        cmd = "create_tvf" if trusted else "create_vf"
        self.connection.execute_command(
            as_root(f"{self.nicctl} {cmd} {pci_id} {num_of_vfs}"),
            shell=True,
            timeout=_NICCTL_LONG_TIMEOUT,
        )
        # Allow VFIO bindings to stabilize after VF creation.
        # Without this delay, the first DPDK process to open a VF may
        # hit "Unable to reset device! Error: 11 (Resource temporarily
        # unavailable)" because the VFIO group/container is not fully
        # initialized yet.
        time.sleep(2)
        # Use vfio_list (mtl_nicctl.sh list) to get clean VF addresses.
        # The create_vf output mixes PF and VF PCI addresses in status
        # messages, while list_vf outputs only VF addresses.
        vfs = self.vfio_list(pci_id)
        self.grant_vfio_access(vfs)
        return vfs

    def grant_vfio_access(self, vfs: list) -> None:
        """Let the test account open the ``/dev/vfio/<group>`` node of each VF.

        A VF is bound to vfio-pci by root, and the IOMMU group node the kernel
        then creates is ``0600 root:root`` unless the host carries the udev rule
        from ``doc/getting_started/run.md`` section 3.1. The suite drives the DUT over SSH as an
        unprivileged account, so without this every case on such a host dies in
        EAL with ``Cannot open /dev/vfio/<group>: Permission denied`` -- a whole
        smoke leg lost to a file mode, which is what three hosts of the fleet
        did while one that happens to carry the rule passed.

        Granting it here rather than asking for the udev rule is deliberate: the
        node is recreated with root ownership every time the VFs are, so a rule
        installed once is a host that silently regresses, while this runs in the
        same session that created them. It is a no-op on a host where the rule
        is in place and the account can already open the node.

        :param vfs: VF PCI addresses whose IOMMU groups have to be openable
        """
        groups = set()
        for vf in vfs:
            try:
                groups.add(self.get_iommu_group(vf))
            except Exception as exc:  # a VF that vanished is nicctl's problem
                logger.debug("No IOMMU group for %s: %s", vf, exc)
        groups -= self._vfio_granted
        if not groups:
            return
        nodes = " ".join(f"{VFIO_DIR}/{group}" for group in sorted(groups))
        res = self.connection.execute_command(
            f"for node in {nodes}; do [ -r $node ] && [ -w $node ] || "
            f"{{ {as_root(f'chown {self._test_user} $node')} && "
            f"{as_root('chmod 0600 $node')}; }} "
            "|| exit 1; done",
            shell=True,
            timeout=_NICCTL_TIMEOUT,
            expected_return_codes=None,
        )
        if res.return_code != 0:
            # Not fatal: the account may already be able to open the node, and a
            # case that cannot says so with the EAL error this docstring names.
            logger.warning(
                "Could not hand %s to %s: %s",
                nodes,
                self._test_user,
                (res.stderr or "").strip(),
            )
            return
        logger.debug("VFIO group node(s) %s now belong to %s", nodes, self._test_user)
        self._vfio_granted |= groups

    @property
    def _test_user(self) -> str:
        """The account the suite reaches this host as (cached)."""
        if not self._remote_user:
            res = self.connection.execute_command(
                "id -un", shell=True, timeout=_NICCTL_TIMEOUT
            )
            self._remote_user = res.stdout.strip()
        return self._remote_user

    def disable_vf(self, pci_id: str) -> None:
        """Remove VFs on NIC.

        Robust against the well-known VFIO refcount hang: if any process
        still holds ``/dev/vfio/<group>`` open, the kernel sysfs write
        ``echo 0 > sriov_numvfs`` blocks forever in
        ``vfio_unregister_group_dev``. We mitigate in three layers:

          1. Wait for the IOMMU group to go idle (lsof poll).
          2. Run ``mtl_nicctl.sh disable_vf`` with a hard timeout.
          3. If it timed out, fall back to PCI remove/rescan — the
             kernel's documented escape hatch that does not wait on
             refcounts.

        Only a timeout takes the escape hatch. A non-zero exit — the script
        rejecting the BDF, a missing dpdk-devbind.py — means the PF
        answered, so a PCI remove/rescan would be gratuitously
        destructive: it re-probes the whole device, which invalidates the
        VFs of every PF on that card and so breaks the *sibling* ports this
        run is still using. Those failures propagate instead, because a PF
        whose VFs could not be destroyed must not go on to be bound to
        vfio-pci for exactly the reason ``bind_pmd`` documents.

        :param pci_id: pci_id of the nic adapter
        """
        self._wait_vfio_idle(pci_id, timeout_s=_VFIO_IDLE_TIMEOUT)
        try:
            self.connection.execute_command(
                as_root(f"{self.nicctl} disable_vf {pci_id}"),
                shell=True,
                timeout=_NICCTL_TIMEOUT,
            )
        except RemoteProcessTimeoutExpired as e:
            logger.warning(
                "disable_vf %s timed out (%s); attempting PCI remove/rescan",
                pci_id,
                e,
            )
            self._force_pci_reset(pci_id)
        except Exception as e:
            # Name the failure before it propagates -- it otherwise surfaces as
            # a bare non-zero exit from a root command with no hint of which
            # stage failed or why the escape hatch was not taken.
            logger.warning(
                "disable_vf %s failed (%s: %s); NOT attempting PCI "
                "remove/rescan -- the PF answered, so a rescan would "
                "re-probe the card and invalidate every sibling port's VFs. "
                "Check that %s accepts this BDF and that dpdk-devbind.py is "
                "present.",
                pci_id,
                type(e).__name__,
                e,
                self.nicctl,
            )
            raise

    def bind_pmd(self, pci_id: str) -> None:
        """Bind a PF/VF to the DPDK PMD driver (vfio-pci).

        A PF and its VFs can share one IOMMU group. If *pci_id* is a PF that
        still has VFs (e.g. left over from an earlier VF-mode test reusing
        session-scoped VFs), binding the bare PF to vfio-pci while its VFs
        remain kernel-bound leaves the group in a mixed state — DPDK then
        fails with "VFIO group is not viable", and a later bind_kernel()
        rebind of the PF in that state has been observed to crash the ice
        driver on re-probe. Destroy any existing VFs first so the PF's
        IOMMU group is entirely kernel-owned before the switch.
        """
        if self.vfio_list(pci_id):
            self.disable_vf(pci_id)
        self.connection.execute_command(
            as_root(f"{self.nicctl} bind_pmd {pci_id}"),
            shell=True,
            timeout=_NICCTL_TIMEOUT,
        )

    def bind_kernel(self, pci_id: str) -> None:
        """Bind VF to kernel driver.

        As in :meth:`disable_vf`, only a timeout warrants the destructive
        PCI remove/rescan.
        """
        self._wait_vfio_idle(pci_id, timeout_s=_VFIO_IDLE_TIMEOUT)
        try:
            self.connection.execute_command(
                as_root(f"{self.nicctl} bind_kernel {pci_id}"),
                shell=True,
                timeout=_NICCTL_TIMEOUT,
            )
        except RemoteProcessTimeoutExpired as e:
            logger.warning(
                "bind_kernel %s timed out (%s); attempting PCI remove/rescan",
                pci_id,
                e,
            )
            self._force_pci_reset(pci_id)
        except Exception as e:
            # As in :meth:`disable_vf`: the PF answered, so the escape hatch
            # stays shut. Say so, and say what to look at.
            logger.warning(
                "bind_kernel %s failed (%s: %s); NOT attempting PCI "
                "remove/rescan -- the PF answered, so a rescan would "
                "re-probe the card and invalidate every sibling port's VFs. "
                "Check that the VF is not still held by vfio-pci.",
                pci_id,
                type(e).__name__,
                e,
            )
            raise

    # ------------------------------------------------------------------
    # Internal helpers
    # ------------------------------------------------------------------

    def _wait_vfio_idle(self, pci_id: str, timeout_s: int) -> bool:
        """Poll until no userspace process holds /dev/vfio/<group> for *pci_id*.

        Returns True if idle (or no VFIO group bound), False on timeout.
        Never raises — best-effort precondition check.
        """
        try:
            res = self.connection.execute_command(
                f"readlink /sys/bus/pci/devices/{pci_id}/iommu_group 2>/dev/null "
                f"| awk -F/ '{{print $NF}}'",
                shell=True,
                timeout=5,
                expected_return_codes=None,
            )
            group = (res.stdout or "").strip()
        except Exception:
            return True  # cannot probe, let nicctl try
        if not group:
            return True
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            try:
                check = self.connection.execute_command(
                    f"fuser /dev/vfio/{group} 2>/dev/null; echo EXIT:$?",
                    shell=True,
                    timeout=5,
                    expected_return_codes=None,
                )
                # fuser exit 1 == no process holds the fd
                if "EXIT:1" in (check.stdout or ""):
                    return True
            except Exception:
                return False
            time.sleep(0.5)
        logger.warning(
            "VFIO group %s for %s still busy after %ds — disable_vf may block",
            group,
            pci_id,
            timeout_s,
        )
        return False

    def _force_pci_reset(self, pci_id: str) -> None:
        """Last-resort: PCI remove + rescan. Does not wait on refcounts."""
        try:
            res = self.connection.execute_command(
                f"echo 1 | {as_root('tee')} /sys/bus/pci/devices/{pci_id}/remove "
                f">/dev/null 2>&1; rc=$?; sleep 1; "
                f"echo 1 | {as_root('tee')} /sys/bus/pci/rescan >/dev/null 2>&1; exit $rc",
                shell=True,
                timeout=15,
                expected_return_codes=None,
            )
            if res.return_code == 0:
                logger.info("PCI %s removed and rescanned", pci_id)
            else:
                logger.error(
                    "PCI %s not removed (rc %s): the removal needs root",
                    pci_id,
                    res.return_code,
                )
        except Exception as e:
            logger.error("PCI reset of %s failed: %s", pci_id, e)

    def get_iommu_group(self, pci_id: str) -> str:
        """Return the IOMMU group number *pci_id* belongs to (cached)."""
        if pci_id not in self._iommu_group_cache:
            res = self.connection.execute_command(
                f"readlink -f /sys/bus/pci/devices/{pci_id}/iommu_group",
                shell=True,
                timeout=_NICCTL_TIMEOUT,
            )
            self._iommu_group_cache[pci_id] = res.stdout.strip().rsplit("/", 1)[-1]
        return self._iommu_group_cache[pci_id]

    def bind_dma(self, nic_pci_id: str) -> str | None:
        """Bind a DMA (Intel DSA) channel on *nic_pci_id*'s own NUMA node to
        vfio-pci, so RxTxApp sessions on it can be given one via --dma_dev
        instead of silently falling back to a per-packet CPU copy
        (rv_init_dma, doc/features/dma.md). Returns the channel's PCI address, or
        None when this host serves none on that node.

        DSA only, never setup_host_dma()'s CBDMA fallback: RxTxApp given a
        CBDMA channel dies with SIGILL during EAL init on the i225 runner.

        Delegates to mtl_engine.dma.setup_host_dma() rather than a bash
        reimplementation: DSA's kernel driver (idxd) has a documented
        use-after-free that can segfault the host on an unsafe unbind (see
        _prepare_idxd_for_unbind() there), which that function avoids and a
        bash version would not have.

        Caller must invoke this before binding anything else on the NIC to
        vfio-pci: on the first call on a given host (before the denylist
        override persists), _prepare_idxd_for_unbind()'s modprobe reload of
        vfio_pci detaches every device already bound to it, DSA or not --
        calling this first means nothing else is bound yet to lose, and
        whatever runs afterward (e.g. create_vfs()) establishes its own
        bindings idempotently regardless of that churn.

        Best-effort: called from the session-scoped host_dma_devices
        fixture, which app_factory and nic_port_list depend on, so a
        DMA-specific problem here must not fail session setup.
        """
        try:
            return setup_host_dma(self.host, nic_pci_id, dma_config=DSA_DEVICE_ID)
        except Exception as e:
            logger.warning(
                "bind_dma %s failed (%s: %s)", nic_pci_id, type(e).__name__, e
            )
            return None

    def prepare_vfs_for_test(self, nic: NetworkInterface) -> list:
        """Prepare VFs for test."""
        if hasattr(self.host, "vfs") and self.host.vfs:
            if hasattr(self.host, "st2110_dev"):
                return [vf for vf in self.host.vfs if vf != self.host.st2110_dev]
        else:
            nic_pci = str(nic.pci_address)
            self.host.vfs = self.vfio_list(nic_pci)
            if not self.host.vfs:
                self.create_vfs(nic_pci)
                self.host.vfs = self.vfio_list(nic_pci)
            # VFs a previous job left behind never went through create_vfs, and
            # their group nodes belong to the root that made them.
            self.grant_vfio_access(self.host.vfs)
        return self.host.vfs


class InterfaceSetup:
    def __init__(
        self,
        hosts,
        mtl_path,
        host_mtl_paths=None,
        capture_pci=None,
        capture_host_name=None,
    ):
        self.hosts = hosts
        self.mtl_path = mtl_path
        self.host_mtl_paths = host_mtl_paths or {}
        self.capture_pci = capture_pci
        self.capture_host_name = capture_host_name
        self.nicctl_objs = {
            host.name: Nicctl(self.host_mtl_paths.get(host.name, mtl_path), host)
            for host in hosts.values()
        }
        self.customs = []
        self.cleanups = []
        self.ip_cleanups = []  # Track (connection, interface, ip) for cleanup

    def _check_pf_not_capture_group(self, host, index: int) -> None:
        """Fail the test if the PF at *index* shares an IOMMU group with the
        capture NIC.

        Binding a PF to vfio-pci for DPDK pulls its whole IOMMU group out of
        kernel ownership; if that group is shared with the capture NIC's
        group (common on dual-port cards), netsniff-ng breaks. This is a
        topology/config problem, not something the test framework should
        silently work around by picking a different interface - fail loudly
        and require the user to configure a topology with the capture NIC on
        an isolated IOMMU group/physical card.

        No-op when no capture PCI address is configured, or when *host* does
        not own the capture NIC (IOMMU group numbers are only comparable
        within the same physical machine).
        """
        if not self.capture_pci or host.name != self.capture_host_name:
            return
        nicctl = self.nicctl_objs[self.capture_host_name]
        pci_addr = host.network_interfaces[index].pci_address.lspci
        if nicctl.get_iommu_group(pci_addr) == nicctl.get_iommu_group(self.capture_pci):
            pytest.fail(
                f"PF interface at index {index} ({pci_addr}) on host {host.name} "
                "shares an IOMMU group/physical card with the capture NIC "
                f"({self.capture_pci}). Configure a topology where the capture "
                "NIC is on a separate IOMMU group/physical card from any PF "
                "used by the test."
            )

    def get_test_interfaces(self, interface_type="VF", count=2, host=None) -> dict:
        """
        Creates VFs and binds them into dpdk or bind PF into dpdk.

        :param interface_type: VF - create X VFs on first available test adapter,
                               PF - prepare list of PFs PCI addresses for test,
                               KERNEL - MTL kernel-socket ports (kernel:<ifname>),
                                    nothing is bound to DPDK,
                               xxVFxPF - create xx number VFs per each PF. E.G if you need 3 VFs
                                    on every PF and you have 2 PF then pass 3VFxPF param with count=6
                                    if you type just VFxPF then one VF will be created on each PF.
        :param count: total number of VFs or PFs needed for test.
        :param host: You can specify host if you need to test only on this host
        :return: Returns dictionary with list of PCI addresses of VFs or PFs per host name.
        """
        if host:
            hosts = [host]
        else:
            hosts = list(self.hosts.values())
        selected_interfaces = {k.name: [] for k in hosts}
        for host in hosts:
            if getattr(host.topology.extra_info, "custom_interface", None):
                selected_interfaces[host.name] = [
                    host.topology.extra_info["custom_interface"]
                ]
                self.customs.append(host.name)
                if len(selected_interfaces[host.name]) < count:
                    raise Exception(
                        f"Not enough interfaces for test on host {host.name} in extra_info.custom_interface"
                    )
            else:
                if interface_type.lower() == "vf":
                    # Spread VFs across all declared PFs (round-robin) so that
                    # sibling test endpoints do not share a single PF's IAVF
                    # mailbox. With one PF declared, behaviour is unchanged
                    # (all VFs created on that PF). With N PFs declared, the
                    # `count` VFs are distributed N-way; remainder lands on
                    # earlier PFs.
                    pfs = host.network_interfaces
                    n_pfs = len(pfs)
                    selected_interfaces[host.name] = []
                    if n_pfs <= 1:
                        per_pf = [count]
                    else:
                        per_pf = [count // n_pfs] * n_pfs
                        for i in range(count % n_pfs):
                            per_pf[i] += 1
                    for i, vfs_count in enumerate(per_pf):
                        if vfs_count <= 0:
                            continue
                        pf_pci = pfs[i].pci_address.lspci
                        vfs = self.nicctl_objs[host.name].create_vfs(pf_pci, vfs_count)
                        selected_interfaces[host.name].extend(vfs[:vfs_count])
                        self.register_cleanup(
                            self.nicctl_objs[host.name],
                            pf_pci,
                            interface_type,
                        )
                elif interface_type.lower() == "pf":
                    if len(host.network_interfaces) < count:
                        raise Exception(
                            f"Not enough interfaces for test on host {host.name} in topology config."
                        )
                    selected_interfaces[host.name] = []
                    for i in range(count):
                        self._check_pf_not_capture_group(host, i)
                        pci_addr = host.network_interfaces[i].pci_address.lspci
                        self.nicctl_objs[host.name].bind_pmd(pci_addr)
                        selected_interfaces[host.name].append(str(pci_addr))
                        self.register_cleanup(
                            self.nicctl_objs[host.name], pci_addr, interface_type
                        )
                elif interface_type.lower() == "kernel":
                    # MTL's kernel-socket datapath. The interface stays with
                    # the kernel, so there is nothing to bind and nothing to
                    # clean up, and -- unlike a DPDK port, which belongs to a
                    # single process -- one interface can carry both ends of a
                    # test as two sockets. That is what lets a single-port card
                    # be tested at all, so the declared ports are reused in
                    # order when the topology has fewer than `count` of them.
                    ifaces = host.network_interfaces
                    if not ifaces:
                        raise Exception(
                            f"No interfaces for test on host {host.name} in topology config."
                        )
                    selected_interfaces[host.name] = [
                        f"kernel:{ifaces[i % len(ifaces)].name}" for i in range(count)
                    ]
                elif "vfxpf" in interface_type.lower():
                    vfs_count = interface_type.lower().split("vfxpf")[0]
                    vfs_count = int(vfs_count) if vfs_count else 1
                    for i in range(count // vfs_count):
                        try:
                            vfs = self.nicctl_objs[host.name].create_vfs(
                                host.network_interfaces[i].pci_address.lspci, vfs_count
                            )
                            selected_interfaces[host.name].extend(vfs)
                            self.register_cleanup(
                                self.nicctl_objs[host.name],
                                host.network_interfaces[i].pci_address.lspci,
                                "VF",
                            )
                        except IndexError:
                            raise Exception(
                                f"Not enough interfaces for test on host {host.name} in topology config. "
                                f"Expected {count // vfs_count} adapters "
                                f"to be able to create total {count} VFs - {vfs_count} per adapter"
                            )
                else:
                    raise Exception(f"Unknown interface type {interface_type}")
        return selected_interfaces

    def get_interfaces_list_single(self, interface_type="VF", count=2) -> list:
        """
        Wrapper for get_test_interfaces method if you use only single node tests and need only list of interfaces
        """
        host = list(self.hosts.values())[0]
        selected_interfaces = self.get_test_interfaces(interface_type, count, host=host)
        return selected_interfaces[host.name]

    def get_mixed_interfaces_list_single(
        self,
        tx_interface_type: str = "PF",
        rx_interface_type: str = "VF",
        tx_index: int = 0,
        rx_index: int = 1,
    ) -> list:
        """
        Get a mixed interface list for single-node tests where TX and RX use different interface types.

        :param tx_interface_type: Type for TX interface (PF or VF)
        :param rx_interface_type: Type for RX interface (PF or VF)
        :param tx_index: Index of NIC from topology for TX. When
            tx_interface_type is "pf", the test fails if this index shares
            an IOMMU group with the capture NIC.
        :param rx_index: Index of NIC from topology for RX (same check as
            tx_index when rx_interface_type is "pf").
        :return: List with [tx_interface, rx_interface]
        :raises pytest.skip: If not enough interfaces are configured in topology
        :raises pytest.fail: If a requested "pf" role's index shares an IOMMU
            group/physical card with the capture NIC - configure the
            topology with the capture NIC on an isolated group/card instead
            of relying on this helper to silently pick a different index.
        """
        host = list(self.hosts.values())[0]

        if getattr(host.topology.extra_info, "custom_interface", None):
            pytest.skip(
                "Mixed interface tests are not supported with extra_info.custom_interface"
            )

        required_nics = max(tx_index, rx_index) + 1
        if len(host.network_interfaces) < required_nics:
            pytest.skip(
                "Mixed interface tests require at least "
                f"{required_nics} network interfaces in topology config. "
                f"Found {len(host.network_interfaces)} interface(s)."
            )

        tx_interface = self._get_single_interface_by_type(
            host, tx_interface_type, tx_index
        )
        rx_interface = self._get_single_interface_by_type(
            host, rx_interface_type, rx_index
        )

        return [tx_interface, rx_interface]

    def _get_single_interface_by_type(
        self, host, interface_type: str, index: int
    ) -> str:
        interface_type = interface_type.lower()
        nicctl = self.nicctl_objs[host.name]
        pci_addr = host.network_interfaces[index].pci_address.lspci

        if interface_type == "pf":
            self._check_pf_not_capture_group(host, index)
            nicctl.bind_pmd(pci_addr)
            self.register_cleanup(nicctl, pci_addr, "PF")
            return str(pci_addr)

        if interface_type == "vf":
            vfs = nicctl.create_vfs(pci_addr, 1)
            if not vfs:
                raise Exception(
                    f"Failed to create VF on PF {pci_addr} for host {host.name}"
                )
            self.register_cleanup(nicctl, pci_addr, "VF")
            return vfs[0]

        raise Exception(f"Unknown interface type {interface_type}")

    def get_pmd_kernel_interfaces(self, interface_type="VF") -> list:
        """
        Get hybrid interface list with one DPDK interface (VF/PF) and one kernel socket interface.
        Requires at least two interfaces configured in topology.

        :param interface_type: Type of DPDK interface (VF or PF)
        :return: List with [dpdk_interface, "kernel:<interface_name>"]
        :raises pytest.skip: If less than 2 interfaces configured in topology
        """

        # Check that we have at least 2 interfaces in topology config
        host = list(self.hosts.values())[0]
        if len(host.network_interfaces) < 2:
            pytest.skip(
                "PMD+kernel tests require at least 2 network interfaces in topology config. "
                f"Found {len(host.network_interfaces)} interface(s). "
                "Add a second interface to topology_config.yaml to run these tests."
            )

        # Get one interface for DPDK mode (creates VF/PF on first interface)
        dpdk_interfaces = self.get_interfaces_list_single(interface_type, count=1)

        # Use second interface from topology for kernel socket mode
        kernel_interface = host.network_interfaces[1].name

        return [dpdk_interfaces[0], f"kernel:{kernel_interface}"]

    def get_native_af_xdp_interfaces(self, count: int = 2) -> list:
        """Return configured kernel interfaces suitable for native AF_XDP."""
        host = list(self.hosts.values())[0]
        usable = []
        for interface in host.network_interfaces:
            result = host.connection.execute_command(
                f"ip -o -4 addr show dev {interface.name}",
                shell=True,
                expected_return_codes=None,
            )
            if result.return_code == 0 and result.stdout.strip():
                usable.append(f"native_af_xdp:{interface.name}")
        if len(usable) < count:
            pytest.skip(
                f"native AF_XDP needs {count} configured kernel interfaces; "
                f"found {usable or 'none'}"
            )
        return usable[:count]

    def register_cleanup(self, nicctl, interface, if_type):
        self.cleanups.append((nicctl, interface, if_type))

    def register_ip_cleanup(self, connection, interface_name: str, ip_address: str):
        """Register kernel interface IP for cleanup after test."""
        self.ip_cleanups.append((connection, interface_name, ip_address))

    def cleanup_kernel_ips(self):
        """Remove all IP addresses configured on kernel interfaces during tests."""
        for connection, interface_name, ip_address in self.ip_cleanups:
            try:
                connection.execute_command(
                    as_root(f"ip addr del {ip_address} dev {interface_name}"),
                    shell=True,
                )
            except Exception:
                pass

    def cleanup(self):
        self.cleanup_kernel_ips()
        # Per-test interface cleanup intentionally does NOT call disable_vf:
        # VFs created at session start by the ``nic_port_list`` fixture are
        # reused across all tests (see Nicctl.create_vfs idempotency), which
        # eliminates the kernel ``vfio_unregister_group_dev`` hang window
        # entirely. We still rebind PFs back to the kernel driver because PF
        # driver state is not session-scoped — different tests need PF in
        # different drivers (ice vs vfio-pci). Each rebind is wrapped so a
        # single stuck device cannot cascade into the rest of the teardown.
        for nicctl, interface, if_type in self.cleanups:
            if if_type.lower() != "pf":
                continue
            try:
                nicctl.bind_kernel(interface)
            except Exception as e:
                logger.warning("PF rebind of %s failed: %s — continuing", interface, e)


def _cleanup_hugepages(host, host_name: str) -> None:
    """Remove stale DPDK hugepage mappings left after SIGKILL."""
    try:
        result = host.connection.execute_command(
            "ls /dev/hugepages/rtemap_* 2>/dev/null | wc -l",
            shell=True,
            timeout=10,
        )
        count = int((result.stdout or "0").strip())
        if count > 0:
            host.connection.execute_command(
                "rm -f /dev/hugepages/rtemap_*",
                shell=True,
                timeout=15,
            )
            logger.info(f"Cleaned {count} stale hugepage files on {host_name}")
    except Exception as e:
        logger.warning(f"Hugepage cleanup on {host_name}: {e}")

    # Clean stale System V shared memory segments left by crashed MTL processes
    try:
        result = host.connection.execute_command(
            "ipcs -m 2>/dev/null | awk 'NR>3 && $6==0 {print $2}'",
            shell=True,
            timeout=10,
        )
        stale_ids = (result.stdout or "").strip().split()
        if stale_ids:
            for shm_id in stale_ids:
                host.connection.execute_command(
                    f"ipcrm -m {shm_id}",
                    shell=True,
                    timeout=5,
                )
            logger.info(
                f"Cleaned {len(stale_ids)} stale SysV SHM segments on {host_name}"
            )
    except Exception as e:
        logger.warning(f"SysV SHM cleanup on {host_name}: {e}")


def _get_dpdk_devbind_path(host) -> str:
    """Return the correct path of dpdk-devbind.py on the host."""
    try:
        from conftest import get_host_mtl_path

        mtl_path = get_host_mtl_path(host)
    except Exception:
        mtl_path = ""
    if mtl_path:
        return f"{mtl_path}/.local_install/dpdk/bin/dpdk-devbind.py"
    return "dpdk-devbind.py"


def _flr_rebind_vf(host, vf: str, host_name: str) -> bool:
    """Unbind, perform FLR, and rebind a single VF to vfio-pci.

    Returns True if the VF ended up bound to vfio-pci.
    """
    devbind = _get_dpdk_devbind_path(host)
    # Unbind
    host.connection.execute_command(
        as_root(
            f"sh -c \"echo '{vf}' > /sys/bus/pci/devices/{vf}/driver/unbind\" "
            "2>/dev/null || true"
        ),
        shell=True,
        timeout=15,
    )
    time.sleep(0.5)

    # Function Level Reset — clears PF queue state
    host.connection.execute_command(
        as_root(
            f'sh -c "echo 1 > /sys/bus/pci/devices/{vf}/reset" 2>/dev/null || true'
        ),
        shell=True,
        timeout=15,
    )
    time.sleep(1)

    # Rebind to vfio-pci
    host.connection.execute_command(
        as_root(f"{devbind} -b vfio-pci {vf}"),
        shell=True,
        timeout=30,
    )
    result = host.connection.execute_command(
        f"{devbind} -s | grep '{vf}' | head -1",
        shell=True,
        timeout=15,
    )
    status = (result.stdout or "").strip()
    bound = "vfio-pci" in status
    if bound:
        logger.debug(f"FLR + rebind VF {vf} on {host_name} — vfio-pci OK")
    else:
        logger.warning(f"VF {vf} on {host_name} NOT bound after FLR: {status}")
    return bound


def reset_vfio_bindings(host, host_name: str, vf_list: list) -> None:
    """Unbind/rebind VFs with FLR to fully reset after a DPDK crash.

    Also kills stale processes and cleans up hugepage files.
    """
    from mtl_engine.execute import kill_stale_processes

    kill_stale_processes(host)
    time.sleep(2)
    _cleanup_hugepages(host, host_name)

    for vf in vf_list:
        if not vf:
            continue
        try:
            _flr_rebind_vf(host, vf, host_name)
        except Exception as e:
            logger.warning(f"Could not reset VF {vf} on {host_name}: {e}")


def ensure_vfio_bound(host, host_name: str, vf_list: list) -> bool:
    """Ensure all VFs are bound to vfio-pci; rebind any that aren't.

    Returns True if any VF had to be rebound.
    """
    any_rebound = False
    devbind = _get_dpdk_devbind_path(host)
    for vf in vf_list:
        if not vf:
            continue
        try:
            result = host.connection.execute_command(
                f"{devbind} -s | grep '{vf}' | head -1",
                shell=True,
                timeout=15,
            )
            status = (result.stdout or "").strip()
            if "drv=vfio-pci" in status:
                continue

            logger.warning(
                f"VF {vf} on {host_name} not bound to vfio-pci "
                f"({status or 'no status'}), rebinding with FLR"
            )
            any_rebound = True
            if _flr_rebind_vf(host, vf, host_name):
                logger.info(f"Rebound VF {vf} on {host_name} — vfio-pci OK")
            else:
                logger.error(f"Failed to rebind VF {vf} on {host_name}")
        except Exception as e:
            logger.warning(f"Could not check VF {vf} on {host_name}: {e}")
    return any_rebound
