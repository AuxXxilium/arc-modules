/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Linux 6.18 drivers/thunderbolt and drivers/net/thunderbolt on Synology's
 * 5.10.55 kernels (the official ones and the dsm_linux custom ones).
 *
 * Included in front of every file of both modules (see Kbuild). It only
 * declares what 5.10.55 lacks or spells another way; nothing here changes a
 * structure the kernel shares with the modules. The kernel headers it maps
 * onto are included first, so that a later #include of them is a no-op and
 * no macro below renames one of their declarations.
 *
 * What could not be expressed here is changed in the sources themselves
 * (patches/): const in the bus/device callbacks, the bus remove callback,
 * the scoped mutex guards, HMAC-SHA256 through the crypto API, the IOMMU
 * DMA protection check and pciehp.
 */
#ifndef _TB_COMPAT_H
#define _TB_COMPAT_H

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/device.h>
#include <linux/pm.h>
#include <linux/acpi.h>
#include <linux/pci.h>
#include <linux/iommu.h>
#include <linux/dmar.h>
#include <linux/crc32.h>
#include <linux/string.h>
#include <linux/string_helpers.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/minmax.h>
#include <linux/highmem.h>
#include <linux/debugfs.h>
#include <linux/units.h>

/* <linux/array_size.h>, <linux/string_choices.h>: compat/include */

/* container_of_const() (6.2) */
#ifndef container_of_const
#define container_of_const(ptr, type, member)				\
	_Generic(ptr,							\
		const typeof(*(ptr)) *: ((const type *)container_of(ptr, type, member)), \
		default: ((type *)container_of(ptr, type, member)))
#endif

/* str_*() (6.2, <linux/string_choices.h>) */
static inline const char *tb_str_yes_no(bool v)
{
	return v ? "yes" : "no";
}
#define str_yes_no tb_str_yes_no

static inline const char *tb_str_enabled_disabled(bool v)
{
	return v ? "enabled" : "disabled";
}
#define str_enabled_disabled tb_str_enabled_disabled

/* crc32c() (6.13 in <linux/crc32.h>): the same CRC as 5.10's __crc32c_le() */
static inline u32 tb_crc32c(u32 crc, const void *p, size_t len)
{
	return __crc32c_le(crc, p, len);
}
#define crc32c tb_crc32c

/* PM helpers (5.17, 5.18) */
#ifndef DEFINE_SIMPLE_DEV_PM_OPS
#define DEFINE_SIMPLE_DEV_PM_OPS(name, suspend_fn, resume_fn) \
	SIMPLE_DEV_PM_OPS(name, suspend_fn, resume_fn)
#endif
#ifndef pm_sleep_ptr
#define pm_sleep_ptr(_ptr) (IS_ENABLED(CONFIG_PM_SLEEP) ? (_ptr) : NULL)
#endif

/*
 * ACPI (5.17, 6.0): acpi_bus_get_device() and acpi_find_child_device()
 * are what these replaced.
 */
static inline struct acpi_device *tb_acpi_fetch_acpi_dev(acpi_handle handle)
{
	struct acpi_device *adev;

	if (acpi_bus_get_device(handle, &adev))
		return NULL;
	return adev;
}
#define acpi_fetch_acpi_dev tb_acpi_fetch_acpi_dev
#define acpi_find_child_by_adr(adev, adr) acpi_find_child_device(adev, adr, false)

/*
 * _OSC USB4 negotiation (5.13): 5.10.55 never asks the firmware for native
 * USB4 control, so it is never granted. That is what a newer kernel sees on
 * a platform that does not offer it: the firmware connection manager stays
 * in charge where there is one (Intel Ice Lake and later, Maple Ridge),
 * the driver's own where there is none (AMD and other USB4 hosts, Barlow
 * Ridge), and every tunnel type is allowed.
 */
#define osc_sb_native_usb4_support_confirmed	false
#define osc_sb_native_usb4_control		0U
#ifndef OSC_USB_USB3_TUNNELING
#define OSC_USB_USB3_TUNNELING			0x00000001
#define OSC_USB_DP_TUNNELING			0x00000002
#define OSC_USB_PCIE_TUNNELING			0x00000004
#define OSC_USB_XDOMAIN				0x00000008
#endif

/*
 * Kernel DMA protection (6.0 asks the IOMMU driver per device): 5.10's own
 * thunderbolt driver reported an IOMMU on the PCI bus whose firmware opted
 * in to DMA protection (DMAR_PLATFORM_OPT_IN), which is what this says.
 */
static inline bool tb_device_iommu_capable(struct device *dev, int cap)
{
	return iommu_present(&pci_bus_type) && dmar_platform_optin();
}
#define device_iommu_capable tb_device_iommu_capable
#ifndef IOMMU_CAP_PRE_BOOT_PROTECTION
#define IOMMU_CAP_PRE_BOOT_PROTECTION 0
#endif

/* eth_hw_addr_set() (5.15) */
static inline void tb_eth_hw_addr_set(struct net_device *dev, const u8 *addr)
{
	memcpy(dev->dev_addr, addr, ETH_ALEN);
}
#define eth_hw_addr_set tb_eth_hw_addr_set

/* netif_napi_add() without the weight (6.1) */
#define netif_napi_add(dev, napi, poll) \
	netif_napi_add(dev, napi, poll, NAPI_POLL_WEIGHT)

/* kmap_local_page() (5.11); no highmem on x86_64 either way */
#ifndef kunmap_local
#define kmap_local_page(page)	kmap_atomic(page)
#define kunmap_local(addr)	kunmap_atomic(addr)
#endif

/* MEGA (5.19, <linux/units.h>) */
#ifndef MEGA
#define MEGA 1000000UL
#endif

/* debugfs_lookup_and_remove() (6.0, in some 5.10.y; probed in Kbuild) */
#ifndef TB_HAVE_DEBUGFS_LOOKUP_AND_REMOVE
static inline void tb_debugfs_lookup_and_remove(const char *name,
						struct dentry *parent)
{
	struct dentry *dentry;

	dentry = debugfs_lookup(name, parent);
	debugfs_remove(dentry);
	dput(dentry);
}
#define debugfs_lookup_and_remove tb_debugfs_lookup_and_remove
#endif

#endif /* _TB_COMPAT_H */
