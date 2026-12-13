// SPDX-License-Identifier: GPL-2.0
/*
 * Asynchronous swap compression for kswapd.
 * Adapted from Kcompressd-Unofficial 0.5 by Masahito Suzuki, based on
 * Kcompressd by Qun-Wei Lin (MediaTek), for the Linux 5.15 page API.
 */

#include <linux/kcompressd.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/writeback.h>

int vm_kcompressd = 24;

/* Keep worker state private so pglist_data retains its Android KMI layout. */
static struct kcompressd_node {
	struct task_struct *task;
	wait_queue_head_t wait;
	spinlock_t lock;
	DECLARE_KFIFO(pages, struct page *, KCOMPRESS_FIFO_SIZE);
} kcompressd_nodes[MAX_NUMNODES];

static void kcompressd_swapout(struct page *page)
{
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_NONE,
		.nr_to_write = SWAP_CLUSTER_MAX,
		.range_start = 0,
		.range_end = LLONG_MAX,
		.for_reclaim = 1,
	};

	/*
	 * The page lock is released when it is queued. Reclaim or a swap fault
	 * may use the page before it reaches this worker, so reacquire the lock
	 * and verify that it still belongs to the swap cache.
	 */
	lock_page(page);
	if (unlikely(!PageSwapCache(page))) {
		unlock_page(page);
		put_page(page);
		return;
	}

	/*
	 * The original reclaim pass cleared the dirty bit before queueing. Clear
	 * it again in case the page was dirtied while it waited in the queue.
	 */
	clear_page_dirty_for_io(page);
	SetPageReclaim(page);
	/* Recheck swap-cache use and architecture state after the queue delay. */
	swap_writepage_kcompressd(page, &wbc);
	put_page(page);
}

bool kcompressd_store(struct page *page)
{
	int nid = page_to_nid(page);
	struct kcompressd_node *node = &kcompressd_nodes[nid];
	unsigned int depth = READ_ONCE(vm_kcompressd);
	struct page *head = NULL;
	unsigned long flags;

	/* Only the node's kswapd submits work, including with MGLRU enabled. */
	if (!depth || current != NODE_DATA(nid)->kswapd || !node->task)
		return false;
	if (!PageAnon(page))
		return false;
	/* Zram still compresses writes when writeback makes reads asynchronous. */
	if (!(data_race(page_swap_info(page)->flags) & SWP_ZRAM))
		return false;

	spin_lock_irqsave(&node->lock, flags);
	if (kfifo_len(&node->pages) >= depth) {
		if (WARN_ON_ONCE(!kfifo_get(&node->pages, &head))) {
			spin_unlock_irqrestore(&node->lock, flags);
			return false;
		}
	}
	get_page(page);
	kfifo_put(&node->pages, page);
	spin_unlock_irqrestore(&node->lock, flags);
	wake_up(&node->wait);

	/*
	 * Let reclaim finish its normal PAGE_SUCCESS handling. The queue
	 * reference keeps the swap-cache page alive until kcompressd locks it.
	 */
	unlock_page(page);

	/* Make room by processing the oldest entry when the queue is full. */
	if (head)
		kcompressd_swapout(head);
	return true;
}

static int kcompressd(void *arg)
{
	struct kcompressd_node *node = arg;
	struct page *page;

	current->flags |= PF_MEMALLOC | PF_SWAPWRITE | PF_KSWAPD;
	for (;;) {
		wait_event(node->wait,
			kthread_should_stop() || !kfifo_is_empty(&node->pages));
		/* Drain queued, locked pages before stopping during memory hotplug. */
		while (kfifo_out_spinlocked(&node->pages, &page, 1, &node->lock)) {
			kcompressd_swapout(page);
			cond_resched();
		}
		if (kthread_should_stop())
			break;
	}
	return 0;
}

/* Called before starting this node's kswapd, with memory hotplug serialized. */
void kcompressd_run(int nid)
{
	struct kcompressd_node *node = &kcompressd_nodes[nid];

	if (node->task)
		return;
	INIT_KFIFO(node->pages);
	spin_lock_init(&node->lock);
	init_waitqueue_head(&node->wait);
	node->task = kthread_run(kcompressd, node, "kcompressd%d", nid);
	if (IS_ERR(node->task)) {
		pr_err("Failed to start kcompressd on node %d: %ld\n",
		       nid, PTR_ERR(node->task));
		node->task = NULL;
	}
}

/* kswapd has stopped, so no producer can enqueue more pages. */
void kcompressd_stop(int nid)
{
	struct kcompressd_node *node = &kcompressd_nodes[nid];

	if (node->task) {
		kthread_stop(node->task);
		node->task = NULL;
	}
}
