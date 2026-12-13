/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_KCOMPRESSD_H
#define _LINUX_KCOMPRESSD_H

#include <linux/types.h>

struct page;
struct writeback_control;

int swap_writepage_sync(struct page *page, struct writeback_control *wbc);

#ifdef CONFIG_KCOMPRESSD
#define KCOMPRESS_FIFO_SIZE 256
extern int vm_kcompressd;

int swap_writepage_kcompressd(struct page *page,
			      struct writeback_control *wbc);

void kcompressd_run(int nid);
void kcompressd_stop(int nid);
bool kcompressd_store(struct page *page);
#else
static inline void kcompressd_run(int nid) { }
static inline void kcompressd_stop(int nid) { }
static inline bool kcompressd_store(struct page *page)
{
	return false;
}
#endif

#endif /* _LINUX_KCOMPRESSD_H */
