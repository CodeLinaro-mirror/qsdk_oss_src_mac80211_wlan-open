#ifndef __BACKPORT_DEVICE_H_
#define __BACKPORT_DEVICE_H_
#include_next <linux/device.h>

#ifdef CPTCFG_MAC80211_ATHMEMDEBUG
#include <linux/ath_memdebug.h>

#undef devm_kmalloc
#define devm_kmalloc(dev, size, gfp) \
	ath_devm_kmalloc(dev, size, gfp, __LINE__, __func__)
#undef devm_kmalloc_array
#define devm_kmalloc_array(dev, n, size, flags) \
	ath_devm_kmalloc_array(dev, n, size, flags, __LINE__, __func__)
#undef devm_kfree
#define devm_kfree(dev, p) \
	ath_devm_kfree(dev, p)
#undef devm_kmemdup
#define devm_kmemdup(dev, src, len, gfp) \
	ath_devm_kmemdup(dev, src, len, gfp, __LINE__, __func__)
#undef devm_get_free_pages
#define devm_get_free_pages(dev, gfp_mask, order) \
	ath_devm_get_free_pages(dev, gfp_mask, order, __LINE__, __func__)
#undef devm_free_pages
#define devm_free_pages(dev, addr) \
	ath_devm_free_pages(dev, addr)

#endif /* CPTCFG_MAC80211_ATHMEMDEBUG */

#ifndef DEVICE_ATTR_ADMIN_RW
#define DEVICE_ATTR_ADMIN_RW(_name) \
	struct device_attribute dev_attr_##_name = __ATTR_RW_MODE(_name, 0600)
#endif

#ifndef DEVICE_ATTR_ADMIN_RO
#define DEVICE_ATTR_ADMIN_RO(_name) \
	struct device_attribute dev_attr_##_name = __ATTR_RO_MODE(_name, 0400)
#endif

#endif /* __BACKPORT_DEVICE_H_ */
