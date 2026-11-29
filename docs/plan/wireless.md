# Wi-Fi and Bluetooth through LKL

The bring-up order is [graphics](gpu.md), Wi-Fi, then Bluetooth. Firmware
loading and power transitions matter for all three. PCIe Wi-Fi can also use
the GPU's DMA and interrupt infrastructure. Each wireless stack needs its
own interfaces for applications.

## Wi-Fi

1. Identify the PCI adapter on the target machine and build its Linux
   driver into LKL, with its firmware. A MediaTek adapter with PCI ID
   `14c3:0608` uses `mt7921e` from the Linux `mt76` stack.
2. Bring up `cfg80211` and `mac80211` with the driver. Expose the network
   interface to SchOS and implement the `nl80211` operations
   `wpa_supplicant` needs for scan, association and key management.
3. Verify a scan, WPA2/WPA3 association and traffic on the target hardware.
   Then test disconnect, reconnect and suspend with Wi-Fi active.

[Linux MT7921 PCI driver](https://github.com/torvalds/linux/blob/v6.12/drivers/net/wireless/mediatek/mt76/mt7921/pci.c) · [Linux cfg80211 API](https://docs.kernel.org/driver-api/80211/cfg80211.html)

## Bluetooth

1. Match the controller by USB interface and build `btusb` into LKL with its chipset
   helpers and firmware. For a combo card, the Bluetooth controller can
   appear on USB while Wi-Fi appears on PCIe.
2. Add USB interface claims and asynchronous transfers for hosted drivers.
   Expose HCI sockets and the Bluetooth management interface BlueZ uses
   for discovery and pairing.
3. Verify discovery, pairing, reconnect and Bluetooth HID. Repeat with
   Wi-Fi active on the combo card, then test suspend and wake.

[BlueZ management API](https://github.com/bluez/bluez/wiki/MGMT)
