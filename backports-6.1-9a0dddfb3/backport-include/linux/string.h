#ifndef __BACKPORT_LINUX_STRING_H
#define __BACKPORT_LINUX_STRING_H
#include_next <linux/string.h>

#ifdef CPTCFG_MAC80211_ATHMEMDEBUG
#include <linux/ath_memdebug.h>

#undef kstrdup
#define kstrdup(s, gfp)			ath_kstrdup(s, gfp, __LINE__, __func__)
#undef kstrndup
#define kstrndup(s, len, gfp)		ath_kstrndup(s, len, gfp, __LINE__, __func__)
#undef kmemdup_nul
#define kmemdup_nul(s, len, gfp)	ath_kmemdup_nul(s, len, gfp, __LINE__, __func__)
#undef memdup_user
#define memdup_user(src, len)		ath_memdup_user(src, len, __LINE__, __func__)
#undef memdup_user_nul
#define memdup_user_nul(src, len)	ath_memdup_user_nul(src, len, __LINE__, __func__)

#endif /* CPTCFG_MAC80211_ATHMEMDEBUG */

#ifndef memset_after
#define memset_after(obj, v, member)					\
({									\
	u8 *__ptr = (u8 *)(obj);					\
	typeof(v) __val = (v);						\
	memset(__ptr + offsetofend(typeof(*(obj)), member), __val,	\
	       sizeof(*(obj)) - offsetofend(typeof(*(obj)), member));	\
})
#endif

#ifndef memset_startat
#define memset_startat(obj, v, member)					\
({									\
	u8 *__ptr = (u8 *)(obj);					\
	typeof(v) __val = (v);						\
	memset(__ptr + offsetof(typeof(*(obj)), member), __val,		\
	       sizeof(*(obj)) - offsetof(typeof(*(obj)), member));	\
})
#endif

#endif /* __BACKPORT_LINUX_STRING_H */
