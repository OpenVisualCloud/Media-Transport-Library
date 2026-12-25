import logging
import re

from mfd_connect.exceptions import ConnectionCalledProcessError

from .root_steps import as_root

logger = logging.getLogger(__name__)

# Allowed parent directories for ramdisk mount points
ALLOWED_MOUNT_PREFIXES = ("/mnt/ramdisk",)
# A tmpfs that each account can write: a RAM disk there is a directory, with no mount.
SHM = "/dev/shm"  # nosec B108


class Ramdisk:
    """A tmpfs that root mounts, or a directory of the account under ``/dev/shm``."""

    def __init__(self, host, mount_point: str, size_gib: int):
        self._host = host
        self._mount_point = self._validate_mount_point(mount_point)
        self._size_gib = size_gib
        self._in_shm = self._mount_point.startswith(f"{SHM}/")

    @staticmethod
    def _validate_mount_point(mount_point: str) -> str:
        """Validate mount point to prevent accidental deletion of important directories."""
        # Normalize path
        mount_point = "/" + mount_point.strip("/")

        # Safety checks
        if (
            not mount_point
            or ".." in mount_point
            or "//" in mount_point
            or not re.match(r"^[a-zA-Z0-9/_-]+$", mount_point)
        ):
            raise ValueError(f"Invalid mount point: {mount_point}")

        # Must be under allowed prefix with at least 2 path components
        path_parts = [p for p in mount_point.split("/") if p]
        if len(path_parts) < 2 or not any(
            mount_point.startswith(p) for p in (*ALLOWED_MOUNT_PREFIXES, f"{SHM}/")
        ):
            raise ValueError(
                f"Mount point must be under {ALLOWED_MOUNT_PREFIXES} or {SHM} "
                f"with at least 2 components: {mount_point}"
            )

        return mount_point

    def is_mounted(self) -> bool:
        """Check if the mount point is currently mounted."""
        try:
            result = self._host.connection.execute_command(
                f"mountpoint -q {self._mount_point}"
            )
            return result.return_code == 0
        except ConnectionCalledProcessError:
            return False

    def _make_in_shm(self):
        self._host.connection.execute_command(
            f"rm -rf {self._mount_point} && mkdir -p {self._mount_point}", shell=True
        )
        free = self._host.connection.execute_command(
            f"df -k --output=avail {SHM} | tail -1; "
            "awk '/^MemAvailable:/ {print $2}' /proc/meminfo",
            shell=True,
        ).stdout.split()
        shm_gib, memory_gib = (int(kib) // 1024**2 for kib in free)
        if min(shm_gib, memory_gib) < self._size_gib:
            self.unmount()
            raise RuntimeError(
                f"{self._mount_point} on {self._host.name} needs {self._size_gib} GiB, "
                f"but {SHM} has {shm_gib} GiB free and the host has {memory_gib} GiB of "
                f"available memory: free memory, or let root make {SHM} larger"
            )

    def mount(self):
        """Mount a tmpfs ramdisk, unmounting any existing mount first."""
        if self._in_shm:
            self._make_in_shm()
            return
        try:
            if self.is_mounted():
                logger.warning(f"{self._mount_point} already mounted, unmounting first")
                self.unmount()

            self._host.connection.execute_command(
                as_root(f"mkdir -p {self._mount_point}")
            )
            self._host.connection.execute_command(
                as_root(
                    f"mount -t tmpfs -o size={self._size_gib}G,nosuid,nodev,noexec "
                    f"tmpfs {self._mount_point}"
                )
            )
            logger.info(f"Mounted ramdisk at {self._mount_point}")
        except ConnectionCalledProcessError as e:
            logger.error(f"Failed to mount ramdisk at {self._mount_point}: {e}")
            raise

    def unmount(self):
        """Unmount the ramdisk and remove the mount point directory."""
        try:
            if self._in_shm:
                self._host.connection.execute_command(f"rm -rf {self._mount_point}")
                return
            if self.is_mounted():
                self._host.connection.execute_command(
                    as_root(f"umount {self._mount_point}")
                )
                logger.info(f"Unmounted {self._mount_point}")

            # Safe to remove - already validated in __init__, check not mounted
            self._host.connection.execute_command(
                as_root(f"rm -rf {self._mount_point}")
            )
            logger.debug(f"Removed directory {self._mount_point}")
        except ConnectionCalledProcessError as e:
            logger.warning(f"Cleanup issue at {self._mount_point}: {e}")
