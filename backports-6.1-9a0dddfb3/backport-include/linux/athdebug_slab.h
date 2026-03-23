/*
 *Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef __ATHDEBUG_SLAB_H
#define __ATHDEBUG_SLAB_H

#include <linux/ath_memdebug.h>
#include_next <linux/vmalloc.h>

#define kmalloc(len, flags)		ath_kmalloc(len, flags, __LINE__, __func__)
#define kmemdup(ptr, len, flags)	ath_kmemdup(ptr, len, flags, __LINE__, __func__)
#define kzalloc(len, flags)		ath_kzalloc(len, flags, __LINE__, __func__)
#define kcalloc(n, len, flags)		ath_kcalloc(n, len, flags, __LINE__, __func__)
#define krealloc(ptr, size, flags)	ath_krealloc(ptr, size, flags, __LINE__, __func__)

#define kmalloc_array(n, size, flags) \
	ath_kmalloc_array(n, size, flags, __LINE__, __func__)
#define kmalloc_node(size, flags, node) \
	ath_kmalloc_node(size, flags, node, __LINE__, __func__)
#define kzalloc_node(size, flags, node) \
	ath_kzalloc_node(size, flags, node, __LINE__, __func__)
#define krealloc_array(ptr, new_n, new_size, flags) \
	ath_krealloc_array(ptr, new_n, new_size, flags, __LINE__, __func__)

#define kmem_cache_alloc(cachep, flags) \
	ath_kmem_cache_alloc(cachep, flags, __LINE__, __func__)
#define kmem_cache_zalloc(cachep, flags) \
	ath_kmem_cache_zalloc(cachep, flags, __LINE__, __func__)
#define kmem_cache_free(cachep, objp) \
	ath_kmem_cache_free(cachep, objp)
#define kmem_cache_alloc_node(cachep, flags, node) \
	ath_kmem_cache_alloc_node(cachep, flags, node, __LINE__, __func__)

#define vmalloc(len)			ath_vmalloc(len, __LINE__, __func__)
#define vzalloc(len)			ath_vzalloc(len, __LINE__, __func__)
#define __vmalloc(size, gfp_mask) \
	ath___vmalloc(size, gfp_mask, __LINE__, __func__)
#define vmalloc_user(size)		ath_vmalloc_user(size, __LINE__, __func__)
#define vmalloc_node(size, node)	ath_vmalloc_node(size, node, __LINE__, __func__)
#define vzalloc_node(size, node)	ath_vzalloc_node(size, node, __LINE__, __func__)
#define vmalloc_32(size)		ath_vmalloc_32(size, __LINE__, __func__)

#define kvmalloc(len, flags)		ath_kvmalloc(len, flags, __LINE__, __func__)
#define kvzalloc(len, flags)		ath_kvzalloc(len, flags, __LINE__, __func__)
#define kvcalloc(n, len, flags)		ath_kvcalloc(n, len, flags, __LINE__, __func__)
#define kvfree(addr)			ath_kvfree(addr)
#define kvmalloc_node(size, flags, node) \
	ath_kvmalloc_node(size, flags, node, __LINE__, __func__)
#define kvrealloc(p, oldsize, newsize, flags) \
	ath_kvrealloc(p, oldsize, newsize, flags, __LINE__, __func__)
#define kvmemdup(src, len, flags) \
	ath_kvmemdup(src, len, flags, __LINE__, __func__)

#define kfree(ptr)			ath_kfree(ptr)
#define vfree(ptr)			ath_vfree(ptr)
#define kfree_sensitive(ptr)		ath_kfree_sensitive(ptr)

#define page_frag_alloc_align(nc, fragsz, gfp_mask, align_mask) \
	ath_page_frag_alloc_align(nc, fragsz, gfp_mask, align_mask, __LINE__, __func__)
#define page_frag_alloc(nc, fragsz, gfp_mask) \
	ath_page_frag_alloc(nc, fragsz, gfp_mask, __LINE__, __func__)
#define page_frag_free(addr)		ath_page_frag_free(addr)

#endif /* __ATHDEBUG_SLAB_H */
