# PTP Guide

> How a program uses the time, and which clock it reads, is in the [Time page](../guide/time.md) of the session API guide.

The Precision Time Protocol (PTP) facilitates global timing accuracy in the microsecond range for all essences.
Typically, a PTP grandmaster is deployed within the network, and clients synchronize with it using tools like ptp4l.
This library includes its own PTP implementation, and a sample application offers the option to enable it.
Please refer to section [Built-in PTP](#2-built-in-ptp) for instructions on how to enable it.

By default, the built-in PTP feature is disabled, and the PTP clock relies on the system time source of the user application (clock_gettime). However, if the built-in PTP is enabled, the internal NIC time will be selected as the PTP source.

PTP pacing (`--pacing_way ptp` / `ST21_TX_PACING_WAY_PTP`) does not take that default: it needs the built-in PTP or a `ptp_get_time_fn` in `mtl_init_params`, which can read a clock that phc2sys disciplines (section 1). Without either, or with `MTL_FLAG_PTP_SOURCE_TSC`, `mtl_init` fails.

## 1. Linux ptp4l Setup to Sync System Time with Grandmaster

Firstly run ptp4l to sync the PHC time with grandmaster, customize the interface as your setup.

```bash
sudo ptp4l -i ens801f2 -m -s -H
```

Then run phc2sys to sync the PHC time to system time, please make sure NTP service is disabled as it has conflict with phc2sys.

```bash
sudo phc2sys -s ens801f2 -m -w
```

## 2. Built-in PTP

This project includes built-in support for the Precision Time Protocol (PTP) protocol, which is also based on the hardware Network Interface Card (NIC) timesync feature. This combination allows for achieving a PTP time clock source with an accuracy of approximately 30ns.

To enable this feature in the RxTxApp sample application, use the `--ptp` argument. The control for the built-in PTP feature is the `MTL_FLAG_PTP_ENABLE` flag in the `mtl_init_params` structure.

Note: Currently, the VF (Virtual Function) does not support the hardware timesync feature. Therefore, for VF deployment, the timestamp of the transmitted (TX) and received (RX) packets is read from the CPU TSC (TimeStamp Counter) instead. In this case, it is not possible to obtain a stable delta in the PTP adjustment, and the maximum accuracy achieved will be up to 1us.

Note: For Intel® E810 and E830 Series Ethernet Adapters, the built-in PTP relies on the hardware timesync feature of the primary port (port 0) of the NIC. If the primary port is not opened/used by MTL (for example, only a secondary port is passed to `mtl_init`), `--ptp` will not work on the secondary port.

Note: For Intel® E610 (ixgbe PMD), use the PF and DPDK 26.07.95_mtl_ or later from `script/mtl_build_dpdk.sh`.
Its patch `0016-net-ixgbe-set-IEEE1588-Tx-timestamp-bit-at-runtime` makes the ixgbe PMD latch the TX timestamp of a PTP packet with no `RTE_LIBRTE_IEEE1588` build option. Do not build DPDK with that option: it also turns off the vector RX path of ixgbe and i40e.
