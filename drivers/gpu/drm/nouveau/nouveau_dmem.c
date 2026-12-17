/*
 * Copyright 2018 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */
#include "nouveau_dmem.h"
#include "nouveau_drv.h"
#include "nouveau_chan.h"
#include "nouveau_dma.h"
#include "nouveau_mem.h"
#include "nouveau_bo.h"
#include "nouveau_svm.h"

#include <nvif/class.h>
#include <nvif/object.h>
#include <nvif/push906f.h>
#include <nvif/if000c.h>
#include <nvif/if500b.h>
#include <nvif/if900b.h>

#include <nvhw/class/cla0b5.h>

#include <linux/sched/mm.h>
#include <linux/hmm.h>
#include <linux/memremap.h>
#include <linux/migrate.h>
#include <linux/jiffies.h>
#include <linux/mmu_notifier.h>

/*
 * FIXME: this is ugly right now we are using TTM to allocate vram and we pin
 * it in vram while in use. We likely want to overhaul memory management for
 * nouveau to be more page like (not necessarily with system page size but a
 * bigger page size) at lowest level and have some shim layer on top that would
 * provide the same functionality as TTM.
 */
#define DMEM_CHUNK_SIZE (2UL << 20)
#define DMEM_CHUNK_NPAGES (DMEM_CHUNK_SIZE >> PAGE_SHIFT)
#define NR_CHUNKS (128)

enum nouveau_aper {
	NOUVEAU_APER_VIRT,
	NOUVEAU_APER_VRAM,
	NOUVEAU_APER_HOST,
};

typedef int (*nouveau_migrate_copy_t)(struct nouveau_drm *drm, u64 npages,
				      enum nouveau_aper, u64 dst_addr,
				      enum nouveau_aper, u64 src_addr);
typedef int (*nouveau_clear_page_t)(struct nouveau_drm *drm, u32 length,
				      enum nouveau_aper, u64 dst_addr);

struct nouveau_dmem_chunk {
	struct list_head list;
	struct nouveau_bo *bo;
	struct nouveau_drm *drm;
	unsigned long callocated;
	struct dev_pagemap pagemap;
};

struct nouveau_dmem_migrate {
	nouveau_migrate_copy_t copy_func;
	nouveau_clear_page_t clear_func;
	/* drm->ttm.chan; serialized with TTM by drm->ttm.chan_lock */
	struct nouveau_channel *chan;
};

struct nouveau_dmem {
	struct nouveau_drm *drm;
	struct nouveau_dmem_migrate migrate;
	struct list_head chunks;
	struct mutex mutex;
	struct page *free_pages;
	struct folio *free_folios;
	spinlock_t lock;
	/* Adds a chunk for migrate on fault, which can't wait to allocate one */
	struct work_struct grow_work;
	/* grow_work disabled by nouveau_dmem_stop_grow(), under grow_lock */
	bool grow_stopped;
	/* Stopped for teardown: never enabled again */
	bool grow_final;
	struct mutex grow_lock;
	/* After a failed chunk allocation, not before this time again */
	unsigned long grow_after;
	/* A migrate on fault copy failed: don't migrate on fault anymore */
	bool fault_copy_failed;
	/* Task in the hmm_range_fault() of a migrate on fault (one at a time) */
	struct task_struct *migrating;
};

struct nouveau_dmem_dma_info {
	dma_addr_t dma_addr;
	size_t size;
};

/*
 * Queues a copy under the lock. migrate_to_ram() holds the lock across its
 * copy and the fence emit instead, as TTM does (nouveau_dmem_copy_folio()).
 */
static int nouveau_dmem_copy(struct nouveau_drm *drm, u64 npages,
			     enum nouveau_aper dst_aper, u64 dst_addr,
			     enum nouveau_aper src_aper, u64 src_addr)
{
	int ret;

	mutex_lock(&drm->ttm.chan_lock);
	ret = drm->dmem->migrate.copy_func(drm, npages, dst_aper, dst_addr,
					   src_aper, src_addr);
	mutex_unlock(&drm->ttm.chan_lock);
	return ret;
}

static int nouveau_dmem_clear(struct nouveau_drm *drm, u32 length,
			      enum nouveau_aper dst_aper, u64 dst_addr)
{
	int ret;

	mutex_lock(&drm->ttm.chan_lock);
	ret = drm->dmem->migrate.clear_func(drm, length, dst_aper, dst_addr);
	mutex_unlock(&drm->ttm.chan_lock);
	return ret;
}

static struct nouveau_dmem_chunk *nouveau_page_to_chunk(struct page *page)
{
	return container_of(page_pgmap(page), struct nouveau_dmem_chunk,
			    pagemap);
}

static struct nouveau_drm *page_to_drm(struct page *page)
{
	struct nouveau_dmem_chunk *chunk = nouveau_page_to_chunk(page);

	return chunk->drm;
}

unsigned long nouveau_dmem_page_addr(struct page *page)
{
	struct nouveau_dmem_chunk *chunk = nouveau_page_to_chunk(page);
	unsigned long off = (page_to_pfn(page) << PAGE_SHIFT) -
				chunk->pagemap.range.start;

	return chunk->bo->offset + off;
}

static void nouveau_dmem_folio_free(struct folio *folio)
{
	struct page *page = &folio->page;
	struct nouveau_dmem_chunk *chunk = nouveau_page_to_chunk(page);
	struct nouveau_dmem *dmem = chunk->drm->dmem;

	spin_lock(&dmem->lock);
	if (folio_order(folio)) {
		page->zone_device_data = dmem->free_folios;
		dmem->free_folios = folio;
	} else {
		page->zone_device_data = dmem->free_pages;
		dmem->free_pages = page;
	}

	WARN_ON(!chunk->callocated);
	chunk->callocated--;
	/*
	 * FIXME when chunk->callocated reach 0 we should add the chunk to
	 * a reclaim list so that it can be freed in case of memory pressure.
	 */
	spin_unlock(&dmem->lock);
}

static void nouveau_dmem_fence_done(struct nouveau_fence **fence)
{
	if (fence) {
		nouveau_fence_wait(*fence, true, false);
		nouveau_fence_unref(fence);
	} else {
		/*
		 * FIXME wait for channel to be IDLE before calling finalizing
		 * the hmem object.
		 */
	}
}

/*
 * Wait for the copy fence, interrupt driven, up to the fence's own timeout,
 * and confirm the copy: a fence signaled with an error, as a channel kill
 * does to its pending fences, doesn't confirm it.
 *
 * Returns 0 on completion, -EBUSY on timeout, -EIO if the fence signaled
 * with an error. Consumes the fence reference.
 */
static int nouveau_dmem_fence_confirm(struct nouveau_fence **fence)
{
	int ret = nouveau_fence_wait(*fence, true, false);

	if (!ret && dma_fence_get_status(&(*fence)->base) < 0)
		ret = -EIO;
	nouveau_fence_unref(fence);

	return ret;
}

/*
 * The copy could not be confirmed (no fence, timeout, or a fence signaled with
 * an error): don't migrate, so finalize restores the original ptes and the
 * source stays valid. The copy engine may still be writing the destination,
 * and there is no telling when it stops, so keep the destination folios: take
 * them out of dst[], so that migrate_vma_pages() doesn't migrate those entries
 * and finalize doesn't free them, and keep their allocation reference. The
 * caller skips the DMA unmap. Only the destination is written by the copy;
 * the source is restored and stays in use. When the source is the DMA-mapped
 * page (migrate on fault), the caller keeps it too, so it isn't freed while
 * the engine may still read it.
 *
 * This is rare: the copy didn't complete within the deadline. Leaking is the
 * safe choice then: the engine may still write the destination, and no
 * completion signal can be relied on to free it (a channel teardown signals
 * pending fences without an error, so a fence callback can't tell a completed
 * copy). The leaked destination stays allocated with its DMA mapping. A fence
 * that can't be emitted (a killed channel, or no ring space for a second)
 * leaves the copy unconfirmed too. A copy that times out, or whose fence
 * can't be emitted, can be aborted again on a later fault, each time leaking
 * its destination; a GPU in that state needs a reset anyway.
 * Migrate on fault turns itself off after such a failure.
 *
 * The leak is just a safety net in experimental code not meant for
 * production. Even as such, with lots of testing, it has never been hit. If
 * it ever becomes a problem, a later fix will be made, if feasible on this
 * hardware.
 */
static void nouveau_dmem_migrate_abort(struct nouveau_drm *drm,
				       struct migrate_vma *args)
{
	unsigned long i;

	for (i = 0; i < args->npages; i++) {
		struct page *dpage = migrate_pfn_to_page(args->dst[i]);

		if (dpage) {
			folio_unlock(page_folio(dpage));
			args->dst[i] = 0;
		}
	}
	NV_ERROR_ONCE(drm, "svm: copy not confirmed, migration aborted\n");
}


/* Locks the destination and maps it for the copy, before the copy lock */
static int nouveau_dmem_map_folio(struct nouveau_drm *drm, struct folio *dfolio,
				  struct nouveau_dmem_dma_info *dma_info)
{
	struct device *dev = drm->dev->dev;
	struct page *dpage = folio_page(dfolio, 0);

	folio_lock(dfolio);

	dma_info->dma_addr = dma_map_page(dev, dpage, 0, page_size(dpage),
					DMA_BIDIRECTIONAL);
	dma_info->size = page_size(dpage);
	if (dma_mapping_error(dev, dma_info->dma_addr))
		return -EIO;
	return 0;
}

/*
 * Queues the copy into a destination mapped by nouveau_dmem_map_folio(), with
 * drm->ttm.chan_lock held. migrate_to_ram() keeps the lock across the copy and
 * its fence, and unmaps the destination if this fails; teardown eviction
 * emits its fence later, as before.
 */
static int nouveau_dmem_copy_folio(struct nouveau_drm *drm,
				   struct folio *sfolio,
				   struct nouveau_dmem_dma_info *dma_info)
{
	struct page *spage = folio_page(sfolio, 0);

	return drm->dmem->migrate.copy_func(drm, folio_nr_pages(sfolio),
					    NOUVEAU_APER_HOST,
					    dma_info->dma_addr,
					    NOUVEAU_APER_VRAM,
					    nouveau_dmem_page_addr(spage));
}

static vm_fault_t nouveau_dmem_migrate_to_ram(struct vm_fault *vmf)
{
	struct nouveau_drm *drm = page_to_drm(vmf->page);
	struct nouveau_dmem *dmem = drm->dmem;
	struct nouveau_fence *fence = NULL;
	struct page *dpage;
	vm_fault_t ret = 0;
	int err, fret = 0;
	struct migrate_vma args = {
		.vma		= vmf->vma,
		.pgmap_owner	= drm->dev,
		.fault_page	= vmf->page,
		.flags		= MIGRATE_VMA_SELECT_DEVICE_PRIVATE |
				  MIGRATE_VMA_SELECT_COMPOUND,
		.src = NULL,
		.dst = NULL,
	};
	unsigned int order, nr;
	struct folio *sfolio, *dfolio;
	struct nouveau_dmem_dma_info dma_info;

	/*
	 * A fault run by the migrate on fault walk of this task (the page moved
	 * to VRAM meanwhile): don't migrate it, its MIGRATE invalidation would
	 * be skipped as the walk's own. The walk then reports the page as ours.
	 */
	if (READ_ONCE(dmem->migrating) == current)
		return 0;

	sfolio = page_folio(vmf->page);
	order = folio_order(sfolio);
	nr = 1 << order;

	/*
	 * Handle partial unmap faults, where the folio is large, but
	 * the pmd is split.
	 */
	if (vmf->pte) {
		order = 0;
		nr = 1;
	}

	if (order)
		args.flags |= MIGRATE_VMA_SELECT_COMPOUND;

	args.start = ALIGN_DOWN(vmf->address, (PAGE_SIZE << order));
	args.vma = vmf->vma;
	args.end = args.start + (PAGE_SIZE << order);
	args.src = kzalloc_objs(*args.src, nr);
	args.dst = kzalloc_objs(*args.dst, nr);

	if (!args.src || !args.dst) {
		ret = VM_FAULT_OOM;
		goto err;
	}
	/*
	 * FIXME what we really want is to find some heuristic to migrate more
	 * than just one page on CPU fault. When such fault happens it is very
	 * likely that more surrounding page will CPU fault too.
	 */
	if (migrate_vma_setup(&args) < 0) {
		ret = VM_FAULT_SIGBUS;
		goto err;
	}
	if (!args.cpages)
		goto done;

	/* Don't queue a copy on a dead channel: it could only be aborted */
	if (atomic_read(&dmem->migrate.chan->killed)) {
		ret = VM_FAULT_SIGBUS;
		goto done;
	}

	/* Allocated before the copy is queued: no allocation can fail after */
	if (nouveau_fence_create(&fence, dmem->migrate.chan)) {
		ret = VM_FAULT_OOM;
		goto done;
	}

	if (order)
		dpage = folio_page(vma_alloc_folio(GFP_HIGHUSER | __GFP_ZERO,
					order, vmf->vma, vmf->address), 0);
	else
		dpage = alloc_page_vma(GFP_HIGHUSER | __GFP_ZERO, vmf->vma,
					vmf->address);
	if (!dpage) {
		kfree(fence);	/* not emitted: not yet a dma_fence */
		ret = VM_FAULT_OOM;
		goto done;
	}

	args.dst[0] = migrate_pfn(page_to_pfn(dpage));
	if (order)
		args.dst[0] |= MIGRATE_PFN_COMPOUND;
	dfolio = page_folio(dpage);

	/* migrate_vma_setup()'s MIGRATE invalidation unmapped it from the GPU */
	err = nouveau_dmem_map_folio(drm, dfolio, &dma_info);
	if (!err) {
		/* Held across copy and fence: nothing is pushed in between */
		mutex_lock(&drm->ttm.chan_lock);
		/* Killed meanwhile: checked again under the lock */
		err = atomic_read(&dmem->migrate.chan->killed) ? -EIO :
		      nouveau_dmem_copy_folio(drm, sfolio, &dma_info);
		if (err) {
			mutex_unlock(&drm->ttm.chan_lock);
			dma_unmap_page(drm->dev->dev, dma_info.dma_addr,
				       dma_info.size, DMA_BIDIRECTIONAL);
		}
	}
	if (err) {
		kfree(fence);	/* not emitted */
		/*
		 * Nothing was copied: free the destination, so that finalize
		 * restores the device private pte instead of mapping it.
		 */
		folio_unlock(dfolio);
		args.dst[0] = 0;
		folio_put(dfolio);
		ret = VM_FAULT_SIGBUS;
		goto done;
	}

	/*
	 * Commit the migration only once the copy is confirmed. Without a
	 * fence the copy can't be confirmed: treat it as failed.
	 */
	fret = nouveau_fence_emit(fence);
	mutex_unlock(&drm->ttm.chan_lock);
	if (fret)
		nouveau_fence_unref(&fence);
	if (!fret)
		fret = nouveau_dmem_fence_confirm(&fence);
	if (fret) {
		/* finalize restores the device private pte, data intact */
		nouveau_dmem_migrate_abort(drm, &args);
		ret = VM_FAULT_SIGBUS;
	} else {
		dma_unmap_page(drm->dev->dev, dma_info.dma_addr, dma_info.size,
			       DMA_BIDIRECTIONAL);
	}
	migrate_vma_pages(&args);
done:
	migrate_vma_finalize(&args);
err:
	kfree(args.src);
	kfree(args.dst);
	return ret;
}

static void nouveau_dmem_folio_split(struct folio *head, struct folio *tail)
{
	struct nouveau_dmem_chunk *chunk;
	struct nouveau_dmem *dmem;

	if (tail == NULL)
		return;
	tail->pgmap = head->pgmap;
	tail->mapping = head->mapping;

	/*
	 * The split hands out a new independently-freeable folio that will
	 * later be released via nouveau_dmem_folio_free(); account for it so
	 * chunk->callocated stays balanced.
	 */
	chunk = nouveau_page_to_chunk(&head->page);
	dmem = chunk->drm->dmem;
	spin_lock(&dmem->lock);
	chunk->callocated++;
	spin_unlock(&dmem->lock);
}

static const struct dev_pagemap_ops nouveau_dmem_pagemap_ops = {
	.folio_free		= nouveau_dmem_folio_free,
	.migrate_to_ram		= nouveau_dmem_migrate_to_ram,
	.folio_split		= nouveau_dmem_folio_split,
};

static int
nouveau_dmem_chunk_alloc(struct nouveau_drm *drm, struct page **ppage,
			 bool is_large)
{
	struct nouveau_dmem_chunk *chunk;
	struct resource *res;
	struct page *page;
	void *ptr;
	unsigned long i, pfn_first, pfn;
	int ret;

	chunk = kzalloc_obj(*chunk);
	if (chunk == NULL) {
		ret = -ENOMEM;
		goto out;
	}

	/* Allocate unused physical address space for device private pages. */
	res = request_free_mem_region(&iomem_resource, DMEM_CHUNK_SIZE * NR_CHUNKS,
				      "nouveau_dmem");
	if (IS_ERR(res)) {
		ret = PTR_ERR(res);
		goto out_free;
	}

	chunk->drm = drm;
	chunk->pagemap.type = MEMORY_DEVICE_PRIVATE;
	chunk->pagemap.range.start = res->start;
	chunk->pagemap.range.end = res->end;
	chunk->pagemap.nr_range = 1;
	chunk->pagemap.ops = &nouveau_dmem_pagemap_ops;
	chunk->pagemap.owner = drm->dev;

	ret = nouveau_bo_new_pin(&drm->client, NOUVEAU_GEM_DOMAIN_VRAM,
				 DMEM_CHUNK_SIZE * NR_CHUNKS, &chunk->bo);
	if (ret)
		goto out_release;

	ptr = memremap_pages(&chunk->pagemap, numa_node_id());
	if (IS_ERR(ptr)) {
		ret = PTR_ERR(ptr);
		goto out_bo_free;
	}

	mutex_lock(&drm->dmem->mutex);
	list_add(&chunk->list, &drm->dmem->chunks);
	mutex_unlock(&drm->dmem->mutex);

	pfn_first = chunk->pagemap.range.start >> PAGE_SHIFT;
	page = pfn_to_page(pfn_first);
	spin_lock(&drm->dmem->lock);

	pfn = pfn_first;
	for (i = 0; i < NR_CHUNKS; i++) {
		int j;

		if (!IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE) || !is_large) {
			for (j = 0; j < DMEM_CHUNK_NPAGES - 1; j++, pfn++) {
				page = pfn_to_page(pfn);
				page->zone_device_data = drm->dmem->free_pages;
				drm->dmem->free_pages = page;
			}
		} else {
			page = pfn_to_page(pfn);
			page->zone_device_data = drm->dmem->free_folios;
			drm->dmem->free_folios = page_folio(page);
			pfn += DMEM_CHUNK_NPAGES;
		}
	}

	/* Move to next page */
	if (is_large) {
		*ppage = &drm->dmem->free_folios->page;
		drm->dmem->free_folios = (*ppage)->zone_device_data;
	} else {
		*ppage = drm->dmem->free_pages;
		drm->dmem->free_pages = (*ppage)->zone_device_data;
	}

	chunk->callocated++;
	spin_unlock(&drm->dmem->lock);

	NV_INFO(drm, "DMEM: registered %ldMB of %sdevice memory %lx %lx\n",
		NR_CHUNKS * DMEM_CHUNK_SIZE >> 20, is_large ? "THP " : "", pfn_first,
		nouveau_dmem_page_addr(page));

	return 0;

out_bo_free:
	nouveau_bo_unpin_del(&chunk->bo);
out_release:
	release_mem_region(chunk->pagemap.range.start, range_len(&chunk->pagemap.range));
out_free:
	kfree(chunk);
out:
	return ret;
}

static void nouveau_dmem_grow(struct nouveau_dmem *dmem)
{
	if (time_after_eq(jiffies, READ_ONCE(dmem->grow_after)))
		schedule_work(&dmem->grow_work);
}

/*
 * Stop growing the pool before the SVM fault worker stops (teardown,
 * suspend): a chunk allocation can wait for GPU work that only the fault
 * worker lets finish. The work is disabled, so it can't be queued again
 * until nouveau_dmem_start_grow() or nouveau_dmem_resume(); with @final
 * (teardown), not at all.
 */
void nouveau_dmem_stop_grow(struct nouveau_drm *drm, bool final)
{
	if (!drm->dmem)
		return;
	/* Teardown and a switcheroo suspend can race */
	mutex_lock(&drm->dmem->grow_lock);
	if (final)
		drm->dmem->grow_final = true;
	if (!drm->dmem->grow_stopped) {
		disable_work_sync(&drm->dmem->grow_work);
		drm->dmem->grow_stopped = true;
	}
	mutex_unlock(&drm->dmem->grow_lock);
}

/* Only undoes nouveau_dmem_stop_grow(): resume can come without suspend */
void nouveau_dmem_start_grow(struct nouveau_drm *drm)
{
	if (!drm->dmem)
		return;
	mutex_lock(&drm->dmem->grow_lock);
	if (drm->dmem->grow_stopped && !drm->dmem->grow_final) {
		enable_work(&drm->dmem->grow_work);
		drm->dmem->grow_stopped = false;
	}
	mutex_unlock(&drm->dmem->grow_lock);
}

/* Migrate on fault turned off for good */
static bool nouveau_dmem_migrate_on_fault_off(struct nouveau_drm *drm)
{
	return !drm->dmem || READ_ONCE(drm->dmem->fault_copy_failed) ||
	       atomic_read(&drm->dmem->migrate.chan->killed);
}

/*
 * Migrate on fault can be used: not after a copy failure, not on a dead copy
 * channel, and not with an empty pool, which is grown meanwhile (see
 * nouveau_dmem_page_alloc_locked()). Migrate on fault is best effort: a fault
 * mapped in system memory meanwhile, e.g. the first ones before the pool has
 * pages, isn't migrated later, as a valid GPU mapping doesn't fault again.
 */
bool nouveau_dmem_migrate_on_fault(struct nouveau_drm *drm)
{
	struct nouveau_dmem *dmem = drm->dmem;
	bool empty;

	if (nouveau_dmem_migrate_on_fault_off(drm))
		return false;
	/*
	 * The copy channel is busy (e.g. a TTM move): its trylock in
	 * nouveau_dmem_migrate_fault() would likely fail, so don't set up a
	 * walk, split a THP or invalidate the range for nothing.
	 */
	if (mutex_is_locked(&drm->ttm.chan_lock))
		return false;
	spin_lock(&dmem->lock);
	empty = !dmem->free_pages;
	spin_unlock(&dmem->lock);
	if (empty)
		nouveau_dmem_grow(dmem);
	return !empty;
}

static void nouveau_dmem_grow_work(struct work_struct *work)
{
	struct nouveau_dmem *dmem = container_of(work, struct nouveau_dmem,
						 grow_work);
	struct page *page;
	bool empty;

	/* Queued again while a failing allocation ran: keep the backoff */
	if (time_before(jiffies, READ_ONCE(dmem->grow_after)))
		return;

	/* Queued again while running: the pool may have been grown already */
	spin_lock(&dmem->lock);
	empty = !dmem->free_pages;
	spin_unlock(&dmem->lock);
	if (!empty)
		return;

	/* Put back the page nouveau_dmem_chunk_alloc() takes for its caller */
	if (nouveau_dmem_chunk_alloc(dmem->drm, &page, false)) {
		/* VRAM full: don't evict for it on every fault */
		WRITE_ONCE(dmem->grow_after, jiffies + 10 * HZ);
		return;
	}
	spin_lock(&dmem->lock);
	page->zone_device_data = dmem->free_pages;
	dmem->free_pages = page;
	nouveau_page_to_chunk(page)->callocated--;
	spin_unlock(&dmem->lock);
}

static struct page *
nouveau_dmem_page_alloc_locked(struct nouveau_drm *drm, bool is_large,
			       bool may_grow)
{
	struct nouveau_dmem_chunk *chunk;
	struct page *page = NULL;
	struct folio *folio = NULL;
	int ret;
	unsigned int order = 0;

	spin_lock(&drm->dmem->lock);
	if (is_large && drm->dmem->free_folios) {
		folio = drm->dmem->free_folios;
		page = &folio->page;
		drm->dmem->free_folios = page->zone_device_data;
		chunk = nouveau_page_to_chunk(&folio->page);
		chunk->callocated++;
		spin_unlock(&drm->dmem->lock);
		order = ilog2(DMEM_CHUNK_NPAGES);
	} else if (!is_large && drm->dmem->free_pages) {
		page = drm->dmem->free_pages;
		drm->dmem->free_pages = page->zone_device_data;
		chunk = nouveau_page_to_chunk(page);
		chunk->callocated++;
		spin_unlock(&drm->dmem->lock);
		folio = page_folio(page);
	} else {
		spin_unlock(&drm->dmem->lock);
		/*
		 * Allocating a chunk can wait for TTM eviction, which can wait
		 * for the faulting GPU work: from a GPU fault, grow the pool
		 * later instead and migrate nothing now.
		 */
		if (!may_grow) {
			nouveau_dmem_grow(drm->dmem);
			return NULL;
		}
		ret = nouveau_dmem_chunk_alloc(drm, &page, is_large);
		if (ret)
			return NULL;
		folio = page_folio(page);
		if (is_large)
			order = ilog2(DMEM_CHUNK_NPAGES);
	}

	zone_device_folio_init(folio, page_pgmap(folio_page(folio, 0)), order);
	return page;
}

static void
nouveau_dmem_page_free_locked(struct nouveau_drm *drm, struct page *page)
{
	unlock_page(page);
	put_page(page);
}

void
nouveau_dmem_resume(struct nouveau_drm *drm)
{
	struct nouveau_dmem_chunk *chunk;
	int ret;

	if (drm->dmem == NULL)
		return;

	nouveau_dmem_start_grow(drm);
	mutex_lock(&drm->dmem->mutex);
	list_for_each_entry(chunk, &drm->dmem->chunks, list) {
		ret = nouveau_bo_pin(chunk->bo, NOUVEAU_GEM_DOMAIN_VRAM, false);
		/* FIXME handle pin failure */
		WARN_ON(ret);
	}
	mutex_unlock(&drm->dmem->mutex);
}

void
nouveau_dmem_suspend(struct nouveau_drm *drm)
{
	struct nouveau_dmem_chunk *chunk;

	if (drm->dmem == NULL)
		return;

	cancel_work_sync(&drm->dmem->grow_work);
	mutex_lock(&drm->dmem->mutex);
	list_for_each_entry(chunk, &drm->dmem->chunks, list)
		nouveau_bo_unpin(chunk->bo);
	mutex_unlock(&drm->dmem->mutex);
}

/*
 * Evict all pages mapping a chunk.
 */
static void
nouveau_dmem_evict_chunk(struct nouveau_dmem_chunk *chunk)
{
	unsigned long i, npages = range_len(&chunk->pagemap.range) >> PAGE_SHIFT;
	unsigned long *src_pfns, *dst_pfns;
	struct nouveau_dmem_dma_info *dma_info;
	struct nouveau_fence *fence;

	src_pfns = kvzalloc_objs(*src_pfns, npages, GFP_KERNEL | __GFP_NOFAIL);
	dst_pfns = kvzalloc_objs(*dst_pfns, npages, GFP_KERNEL | __GFP_NOFAIL);
	dma_info = kvzalloc_objs(*dma_info, npages, GFP_KERNEL | __GFP_NOFAIL);

	migrate_device_range(src_pfns, chunk->pagemap.range.start >> PAGE_SHIFT,
			npages);

	for (i = 0; i < npages; i++) {
		if (src_pfns[i] & MIGRATE_PFN_MIGRATE) {
			struct page *dpage;
			struct folio *folio = page_folio(
				migrate_pfn_to_page(src_pfns[i]));
			unsigned int order = folio_order(folio);

			if (src_pfns[i] & MIGRATE_PFN_COMPOUND) {
				dpage = folio_page(
						folio_alloc(
						GFP_HIGHUSER_MOVABLE, order), 0);
			} else {
				/*
				 * _GFP_NOFAIL because the GPU is going away and there
				 * is nothing sensible we can do if we can't copy the
				 * data back.
				 */
				dpage = alloc_page(GFP_HIGHUSER | __GFP_NOFAIL);
			}

			dst_pfns[i] = migrate_pfn(page_to_pfn(dpage));
			if (nouveau_dmem_map_folio(chunk->drm,
						   page_folio(dpage),
						   &dma_info[i]))
				continue;
			mutex_lock(&chunk->drm->ttm.chan_lock);
			nouveau_dmem_copy_folio(chunk->drm,
				page_folio(migrate_pfn_to_page(src_pfns[i])),
				&dma_info[i]);
			mutex_unlock(&chunk->drm->ttm.chan_lock);
		}
	}

	nouveau_fence_new(&fence, chunk->drm->dmem->migrate.chan);
	migrate_device_pages(src_pfns, dst_pfns, npages);
	nouveau_dmem_fence_done(&fence);
	migrate_device_finalize(src_pfns, dst_pfns, npages);
	kvfree(src_pfns);
	kvfree(dst_pfns);
	for (i = 0; i < npages; i++)
		dma_unmap_page(chunk->drm->dev->dev, dma_info[i].dma_addr,
				dma_info[i].size, DMA_BIDIRECTIONAL);
	kvfree(dma_info);
}

void
nouveau_dmem_fini(struct nouveau_drm *drm)
{
	struct nouveau_dmem_chunk *chunk, *tmp;

	if (drm->dmem == NULL)
		return;

	cancel_work_sync(&drm->dmem->grow_work);
	mutex_lock(&drm->dmem->mutex);

	list_for_each_entry_safe(chunk, tmp, &drm->dmem->chunks, list) {
		nouveau_dmem_evict_chunk(chunk);
		nouveau_bo_unpin_del(&chunk->bo);
		WARN_ON(chunk->callocated);
		list_del(&chunk->list);
		memunmap_pages(&chunk->pagemap);
		release_mem_region(chunk->pagemap.range.start,
				   range_len(&chunk->pagemap.range));
		kfree(chunk);
	}

	mutex_unlock(&drm->dmem->mutex);
}

static int
nvc0b5_migrate_copy(struct nouveau_drm *drm, u64 npages,
		    enum nouveau_aper dst_aper, u64 dst_addr,
		    enum nouveau_aper src_aper, u64 src_addr)
{
	struct nvif_push *push = &drm->dmem->migrate.chan->chan.push;
	u32 launch_dma = 0;
	int ret;

	ret = PUSH_WAIT(push, 13);
	if (ret)
		return ret;

	if (src_aper != NOUVEAU_APER_VIRT) {
		switch (src_aper) {
		case NOUVEAU_APER_VRAM:
			PUSH_IMMD(push, NVA0B5, SET_SRC_PHYS_MODE,
				  NVDEF(NVA0B5, SET_SRC_PHYS_MODE, TARGET, LOCAL_FB));
			break;
		case NOUVEAU_APER_HOST:
			PUSH_IMMD(push, NVA0B5, SET_SRC_PHYS_MODE,
				  NVDEF(NVA0B5, SET_SRC_PHYS_MODE, TARGET, COHERENT_SYSMEM));
			break;
		default:
			return -EINVAL;
		}

		launch_dma |= NVDEF(NVA0B5, LAUNCH_DMA, SRC_TYPE, PHYSICAL);
	}

	if (dst_aper != NOUVEAU_APER_VIRT) {
		switch (dst_aper) {
		case NOUVEAU_APER_VRAM:
			PUSH_IMMD(push, NVA0B5, SET_DST_PHYS_MODE,
				  NVDEF(NVA0B5, SET_DST_PHYS_MODE, TARGET, LOCAL_FB));
			break;
		case NOUVEAU_APER_HOST:
			PUSH_IMMD(push, NVA0B5, SET_DST_PHYS_MODE,
				  NVDEF(NVA0B5, SET_DST_PHYS_MODE, TARGET, COHERENT_SYSMEM));
			break;
		default:
			return -EINVAL;
		}

		launch_dma |= NVDEF(NVA0B5, LAUNCH_DMA, DST_TYPE, PHYSICAL);
	}

	PUSH_MTHD(push, NVA0B5, OFFSET_IN_UPPER,
		  NVVAL(NVA0B5, OFFSET_IN_UPPER, UPPER, upper_32_bits(src_addr)),

				OFFSET_IN_LOWER, lower_32_bits(src_addr),

				OFFSET_OUT_UPPER,
		  NVVAL(NVA0B5, OFFSET_OUT_UPPER, UPPER, upper_32_bits(dst_addr)),

				OFFSET_OUT_LOWER, lower_32_bits(dst_addr),
				PITCH_IN, PAGE_SIZE,
				PITCH_OUT, PAGE_SIZE,
				LINE_LENGTH_IN, PAGE_SIZE,
				LINE_COUNT, npages);

	PUSH_MTHD(push, NVA0B5, LAUNCH_DMA, launch_dma |
		  NVDEF(NVA0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE, NON_PIPELINED) |
		  NVDEF(NVA0B5, LAUNCH_DMA, FLUSH_ENABLE, TRUE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, SEMAPHORE_TYPE, NONE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, INTERRUPT_TYPE, NONE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, SRC_MEMORY_LAYOUT, PITCH) |
		  NVDEF(NVA0B5, LAUNCH_DMA, DST_MEMORY_LAYOUT, PITCH) |
		  NVDEF(NVA0B5, LAUNCH_DMA, MULTI_LINE_ENABLE, TRUE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, REMAP_ENABLE, FALSE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, BYPASS_L2, USE_PTE_SETTING));
	return 0;
}

static int
nvc0b5_migrate_clear(struct nouveau_drm *drm, u32 length,
		     enum nouveau_aper dst_aper, u64 dst_addr)
{
	struct nvif_push *push = &drm->dmem->migrate.chan->chan.push;
	u32 launch_dma = 0;
	int ret;

	ret = PUSH_WAIT(push, 12);
	if (ret)
		return ret;

	switch (dst_aper) {
	case NOUVEAU_APER_VRAM:
		PUSH_IMMD(push, NVA0B5, SET_DST_PHYS_MODE,
			  NVDEF(NVA0B5, SET_DST_PHYS_MODE, TARGET, LOCAL_FB));
		break;
	case NOUVEAU_APER_HOST:
		PUSH_IMMD(push, NVA0B5, SET_DST_PHYS_MODE,
			  NVDEF(NVA0B5, SET_DST_PHYS_MODE, TARGET, COHERENT_SYSMEM));
		break;
	default:
		return -EINVAL;
	}

	launch_dma |= NVDEF(NVA0B5, LAUNCH_DMA, DST_TYPE, PHYSICAL);

	PUSH_MTHD(push, NVA0B5, SET_REMAP_CONST_A, 0,
				SET_REMAP_CONST_B, 0,

				SET_REMAP_COMPONENTS,
		  NVDEF(NVA0B5, SET_REMAP_COMPONENTS, DST_X, CONST_A) |
		  NVDEF(NVA0B5, SET_REMAP_COMPONENTS, DST_Y, CONST_B) |
		  NVDEF(NVA0B5, SET_REMAP_COMPONENTS, COMPONENT_SIZE, FOUR) |
		  NVDEF(NVA0B5, SET_REMAP_COMPONENTS, NUM_DST_COMPONENTS, TWO));

	PUSH_MTHD(push, NVA0B5, OFFSET_OUT_UPPER,
		  NVVAL(NVA0B5, OFFSET_OUT_UPPER, UPPER, upper_32_bits(dst_addr)),

				OFFSET_OUT_LOWER, lower_32_bits(dst_addr));

	PUSH_MTHD(push, NVA0B5, LINE_LENGTH_IN, length >> 3);

	PUSH_MTHD(push, NVA0B5, LAUNCH_DMA, launch_dma |
		  NVDEF(NVA0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE, NON_PIPELINED) |
		  NVDEF(NVA0B5, LAUNCH_DMA, FLUSH_ENABLE, TRUE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, SEMAPHORE_TYPE, NONE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, INTERRUPT_TYPE, NONE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, SRC_MEMORY_LAYOUT, PITCH) |
		  NVDEF(NVA0B5, LAUNCH_DMA, DST_MEMORY_LAYOUT, PITCH) |
		  NVDEF(NVA0B5, LAUNCH_DMA, MULTI_LINE_ENABLE, FALSE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, REMAP_ENABLE, TRUE) |
		  NVDEF(NVA0B5, LAUNCH_DMA, BYPASS_L2, USE_PTE_SETTING));
	return 0;
}

static int
nouveau_dmem_migrate_init(struct nouveau_drm *drm)
{
	switch (drm->ttm.copy.oclass) {
	case PASCAL_DMA_COPY_A:
	case PASCAL_DMA_COPY_B:
	case  VOLTA_DMA_COPY_A:
	case TURING_DMA_COPY_A:
		drm->dmem->migrate.copy_func = nvc0b5_migrate_copy;
		drm->dmem->migrate.clear_func = nvc0b5_migrate_clear;
		drm->dmem->migrate.chan = drm->ttm.chan;
		return 0;
	default:
		break;
	}
	return -ENODEV;
}

void
nouveau_dmem_init(struct nouveau_drm *drm)
{
	int ret;

	/* This only make sense on PASCAL or newer */
	if (drm->client.device.info.family < NV_DEVICE_INFO_V0_PASCAL)
		return;

	if (!(drm->dmem = kzalloc_obj(*drm->dmem)))
		return;

	drm->dmem->drm = drm;
	mutex_init(&drm->dmem->mutex);
	INIT_LIST_HEAD(&drm->dmem->chunks);
	mutex_init(&drm->dmem->mutex);
	spin_lock_init(&drm->dmem->lock);
	INIT_WORK(&drm->dmem->grow_work, nouveau_dmem_grow_work);
	mutex_init(&drm->dmem->grow_lock);
	drm->dmem->grow_after = jiffies;

	/* Initialize migration dma helpers before registering memory */
	ret = nouveau_dmem_migrate_init(drm);
	if (ret) {
		kfree(drm->dmem);
		drm->dmem = NULL;
	}
}

static unsigned long nouveau_dmem_migrate_copy_one(struct nouveau_drm *drm,
		struct vm_area_struct *vma, unsigned long src,
		struct nouveau_dmem_dma_info *dma_info, u64 *pfn, bool fault)
{
	struct device *dev = drm->dev->dev;
	struct page *dpage, *spage;
	unsigned long paddr;
	bool is_large = false;
	unsigned long mpfn;

	spage = migrate_pfn_to_page(src);
	if (!(src & MIGRATE_PFN_MIGRATE))
		goto out;

	is_large = src & MIGRATE_PFN_COMPOUND;
	/* From a fault the caller holds ttm.chan_lock, and no chunk is added */
	dpage = nouveau_dmem_page_alloc_locked(drm, is_large, !fault);
	if (!dpage)
		goto out;

	paddr = nouveau_dmem_page_addr(dpage);
	if (spage) {
		/* The engine only reads the source */
		dma_info->dma_addr = dma_map_page(dev, spage, 0, page_size(spage),
					 DMA_TO_DEVICE);
		dma_info->size = page_size(spage);
		if (dma_mapping_error(dev, dma_info->dma_addr))
			goto out_free_page;
		if ((fault ? drm->dmem->migrate.copy_func : nouveau_dmem_copy)(
			drm, folio_nr_pages(page_folio(spage)),
			NOUVEAU_APER_VRAM, paddr, NOUVEAU_APER_HOST,
			dma_info->dma_addr))
			goto out_dma_unmap;
	} else {
		dma_info->dma_addr = DMA_MAPPING_ERROR;
		if ((fault ? drm->dmem->migrate.clear_func : nouveau_dmem_clear)(
			drm, page_size(dpage), NOUVEAU_APER_VRAM, paddr))
			goto out_free_page;
	}

	*pfn = NVIF_VMM_PFNMAP_V0_V | NVIF_VMM_PFNMAP_V0_VRAM |
		((paddr >> PAGE_SHIFT) << NVIF_VMM_PFNMAP_V0_ADDR_SHIFT);
	/* A hole gets a writable pte in a writable vma (migrate_vma_pages()) */
	if ((src & MIGRATE_PFN_WRITE) || (!spage && (vma->vm_flags & VM_WRITE)))
		*pfn |= NVIF_VMM_PFNMAP_V0_W;
	mpfn = migrate_pfn(page_to_pfn(dpage));
	if (folio_order(page_folio(dpage)))
		mpfn |= MIGRATE_PFN_COMPOUND;
	return mpfn;

out_dma_unmap:
	dma_unmap_page(dev, dma_info->dma_addr, dma_info->size, DMA_TO_DEVICE);
out_free_page:
	nouveau_dmem_page_free_locked(drm, dpage);
out:
	*pfn = NVIF_VMM_PFNMAP_V0_NONE;
	return 0;
}

static unsigned long
nouveau_dmem_migrate_alloc_and_copy(struct nouveau_drm *drm,
		struct migrate_vma *args,
		struct nouveau_dmem_dma_info *dma_info, u64 *pfns,
		unsigned long *nr_dma_out, unsigned long *order_out,
		bool fault)
{
	unsigned long addr = args->start, nr_dma = 0, i;
	unsigned long order = 0;

	for (i = 0; addr < args->end; ) {
		struct folio *folio;

		args->dst[i] = nouveau_dmem_migrate_copy_one(drm, args->vma,
				args->src[i], dma_info + nr_dma, pfns + i,
				fault);
		if (!args->dst[i]) {
			i++;
			addr += PAGE_SIZE;
			continue;
		}
		if (!dma_mapping_error(drm->dev->dev, dma_info[nr_dma].dma_addr))
			nr_dma++;
		folio = page_folio(migrate_pfn_to_page(args->dst[i]));
		order = folio_order(folio);
		i += 1 << order;
		addr += (1 << order) * PAGE_SIZE;
	}

	*nr_dma_out = nr_dma;
	*order_out = order;
	return i;
}

static void nouveau_dmem_migrate_chunk(struct nouveau_drm *drm,
		struct nouveau_svmm *svmm, struct migrate_vma *args,
		struct nouveau_dmem_dma_info *dma_info, u64 *pfns)
{
	struct nouveau_fence *fence;
	unsigned long nr_dma, order, i;

	i = nouveau_dmem_migrate_alloc_and_copy(drm, args, dma_info, pfns,
						&nr_dma, &order, false);

	nouveau_fence_new(&fence, drm->dmem->migrate.chan);
	migrate_vma_pages(args);
	nouveau_dmem_fence_done(&fence);
	nouveau_pfns_map(svmm, args->vma->vm_mm, args->start, pfns, i, order);

	while (nr_dma--) {
		dma_unmap_page(drm->dev->dev, dma_info[nr_dma].dma_addr,
				dma_info[nr_dma].size, DMA_TO_DEVICE);
	}
	migrate_vma_finalize(args);
}

/*
 * Encode an hmm_range_fault() pfn for @start into the nouveau PFNMAP format,
 * shared by nouveau_hmm_convert_pfn() and the in-place map in
 * nouveau_dmem_migrate_fault(). With @huge, a huge CPU page is mapped by one
 * GPU mapping of its size, otherwise by its 4 KiB page at @start.
 */
u64 nouveau_dmem_hmm_pfn_to_map(unsigned long hmm_pfn, unsigned long start,
				unsigned long *map_addr,
				unsigned int *page_shift, bool huge)
{
	unsigned long order;
	struct page *page;
	u64 pfn;

	*map_addr = start;
	*page_shift = PAGE_SHIFT;

	if (!(hmm_pfn & HMM_PFN_VALID))
		return NVIF_VMM_PFNMAP_V0_NONE;

	page = hmm_pfn_to_page(hmm_pfn);

	order = hmm_pfn_to_map_order(hmm_pfn);
	if (order && huge) {
		*page_shift = order + PAGE_SHIFT;
		*map_addr = start & ~((1UL << *page_shift) - 1);
		page -= (start - *map_addr) >> PAGE_SHIFT;
	}

	if (is_device_private_page(page))
		pfn = nouveau_dmem_page_addr(page) |
			NVIF_VMM_PFNMAP_V0_V | NVIF_VMM_PFNMAP_V0_VRAM;
	else
		pfn = page_to_phys(page) |
			NVIF_VMM_PFNMAP_V0_V | NVIF_VMM_PFNMAP_V0_HOST;
	if (hmm_pfn & HMM_PFN_WRITE)
		pfn |= NVIF_VMM_PFNMAP_V0_W;

	return pfn;
}

/*
 * Fault a range in and migrate it to VRAM.
 * Returns 0 on success, or an error (so the caller
 * falls back to nouveau_range_fault()) if nothing could be mapped.
 */
int
nouveau_dmem_migrate_fault(struct nouveau_drm *drm, struct nouveau_svmm *svmm,
			   struct mmu_interval_notifier *notifier,
			   unsigned long start, unsigned long end,
			   unsigned long hmm_flags,
			   u64 *out_pfn0, unsigned long *out_addr,
			   unsigned int *out_shift)
{
	unsigned long timeout =
		jiffies + msecs_to_jiffies(HMM_RANGE_DEFAULT_TIMEOUT);
	unsigned long npages = (end - start) >> PAGE_SHIFT;
	struct mm_struct *mm = notifier->mm;
	/* One page per fault: faulting in whole THPs is left for later */
	struct nouveau_dmem_dma_info dma_info[1];
	unsigned long src_pfn = 0, dst_pfn = 0;
	DEFINE_RAW_FLEX(struct nouveau_pfnmap_args, args, p.phys, 1);
	struct nouveau_fence *fence = NULL;
	struct migrate_vma migrate = {
		.start		= start,
		.end		= end,
		.src		= &src_pfn,
		.dst		= &dst_pfn,
		.pgmap_owner	= drm->dev,
		/*
		 * No MIGRATE_VMA_SELECT_COMPOUND: the fault range is a single
		 * page, so a THP covering it is split before migrating, and
		 * stays split if the migration then fails. Faulting in whole
		 * THPs is left for later.
		 */
		.flags		= MIGRATE_VMA_SELECT_SYSTEM,
	};
	struct hmm_range range = {
		.notifier		= notifier,
		.start			= start,
		.end			= end,
		.dev_private_owner	= drm->dev,
		.migrate		= &migrate,
		.default_flags		= hmm_flags | HMM_PFN_REQ_MIGRATE,
	};
	unsigned long nr_dma, order, n, i;
	unsigned long hmm_pfn0 = 0;
	bool migrated, locked;
	u64 *pfns = args->p.phys;
	int ret, fret = 0;

	if (WARN_ON_ONCE(npages != 1))
		return -EINVAL;
	/* As nouveau_pfns_alloc() sets up the arguments */
	args->i.type = NVIF_IOCTL_V0_MTHD;
	args->m.method = NVIF_VMM_V0_PFNMAP;
	args->p.page = PAGE_SHIFT;

	/* hmm_range_fault() shares the source pfn array with migrate_vma. */
	range.hmm_pfns = migrate.src;

	do {
		range.notifier_seq = mmu_interval_read_begin(notifier);
		mmap_read_lock(mm);

		/*
		 * With the mmap lock held throughout, as migration needs: a
		 * stalled page, or one whose fault never resolves, blocks SVM
		 * fault handling for the GPU, as it blocks a CPU access to it,
		 * and as with any locked hmm_range_fault().
		 */
		WRITE_ONCE(drm->dmem->migrating, current);
		ret = hmm_range_fault(&range);
		WRITE_ONCE(drm->dmem->migrating, NULL);
		if (ret)	/* nothing stays collected on error */
			goto unlock;
		/*
		 * Snapshot the pfn before migrate_hmm_range_setup() overwrites the
		 * shared array; used to map in place if nothing migrates.
		 */
		hmm_pfn0 = range.hmm_pfns[0];
		migrate_hmm_range_setup(&range);
		/*
		 * An invalidation racing in after the walk would fail the
		 * read_retry() below anyway: abort and retry before the copy.
		 */
		if (mmu_interval_check_retry(notifier, range.notifier_seq)) {
			ret = -EBUSY;
			migrate_vma_pages(&migrate);
			migrate_vma_finalize(&migrate);
			goto unlock;
		}

		/*
		 * Our own MIGRATE invalidation leaves the GPU page table alone:
		 * when something is to be copied, clear the range first, so that
		 * the GPU can't write a source page during the copy. With
		 * migrate on fault the GPU maps 4 KiB pages only (see
		 * nouveau_hmm_convert_pfn()), so this clears exactly the range.
		 */
		if (migrate.cpages) {
			mutex_lock(&svmm->mutex);
			nouveau_svmm_invalidate(svmm, start, end);
			mutex_unlock(&svmm->mutex);
		}

		/*
		 * From a GPU fault the copy channel is only tried: TTM can hold
		 * it while it waits for the faulting GPU work (see
		 * nouveau_bo_move_m2mf()). The copies and their fence are issued
		 * under it at once, the fence allocated before (mapping a source
		 * for DMA under it doesn't enter reclaim). If it is busy,
		 * nothing is migrated now. TTM work queued on the channel before
		 * the copy can still wait for the faulting work: the copy then
		 * times out and is aborted (see nouveau_dmem_fence_confirm()).
		 */
		locked = migrate.cpages &&
			 !nouveau_fence_create(&fence, drm->dmem->migrate.chan);
		if (locked && !mutex_trylock(&drm->ttm.chan_lock)) {
			kfree(fence);	/* not emitted: not yet a dma_fence */
			fence = NULL;
			locked = false;
		}
		/*
		 * Killed meanwhile: checked again under the lock. Then reserve
		 * ring space for all copies and their fence at once (13 words
		 * per copy or clear, nvc0b5_migrate_copy(), and at most 13 for
		 * the fence, gv100_fence_emit32()), so that the fence never
		 * waits after the copies, while the GPU fault isn't replayed.
		 * PUSH_WAIT() returns at once when there is room; only a full
		 * ring makes it wait, as for any user of the channel (TTM
		 * too), bounded by the channel's own timeout. The copy engine
		 * may not progress while the fault is unreplayed (see the
		 * replay below), so a full ring may not drain before it: the
		 * reservation then times out, and migrate on fault turns
		 * itself off, with a one-time warning in the kernel log, so
		 * the rest of the fault batch maps in place without waiting
		 * again. A full ring is rare: in testing (over 50 OpenCL runs
		 * with migrate on fault) it never happened. Waiting without
		 * blocking would need support in the nvif channel layer; for
		 * this experimental support the channel's own wait is used.
		 */
		if (locked &&
		    (atomic_read(&drm->dmem->migrate.chan->killed) ||
		     PUSH_WAIT(&drm->dmem->migrate.chan->chan.push,
			       13 * npages + 13))) {
			WRITE_ONCE(drm->dmem->fault_copy_failed, true);
			NV_ERROR_ONCE(drm,
				      "svm: copy channel stalled or dead, no more migrate on fault\n");
			mutex_unlock(&drm->ttm.chan_lock);
			kfree(fence);	/* not emitted */
			fence = NULL;
			locked = false;
		}
		migrated = false;
		if (locked) {
			n = nouveau_dmem_migrate_alloc_and_copy(drm, &migrate,
					dma_info, pfns, &nr_dma, &order, true);
			/* Only a migrated page has a copy to fence */
			for (i = 0; i < npages; i++)
				migrated |= !!migrate.dst[i];
			if (migrated)
				fret = nouveau_fence_emit(fence);
			mutex_unlock(&drm->ttm.chan_lock);
			if (!migrated) {
				kfree(fence);	/* not emitted */
				fence = NULL;
			} else if (fret) {
				nouveau_fence_unref(&fence);
			}
		} else {
			for (i = 0; i < npages; i++)
				pfns[i] = NVIF_VMM_PFNMAP_V0_NONE;
			n = npages;
			nr_dma = 0;
			order = 0;
		}

		/*
		 * The fault-in path must replay the faulting channel before waiting on
		 * the copy fence: with the fault still unreplayed the copy does not
		 * make progress. GPU has no mapping so it might refault, until it
		 * gets the migrated or mirrored mapping; it is mapped only once the
		 * copy is confirmed. In practice such a refault doesn't hold up the
		 * copy; as a safety net, if the copy doesn't complete by the
		 * deadline, the migration is aborted and the fault is mapped in place.
		 * Faults are handled one page each, so this replays once per
		 * migrated page. The replay is global: warps still waiting on
		 * pages of the batch not mapped yet fault again, so fault
		 * buffer entries grow with replays times waiting warps. They
		 * collapse into the same faults when handled: in testing (64
		 * pages), 3.6 times the entries without migrate on fault, for
		 * about the same number of handled faults. Replaying once per
		 * batch, after queuing all its copies, is left for later.
		 */
		if (drm->svm && migrated && !fret)
			nouveau_svm_fault_replay(drm->svm);

		/*
		 * Without a fence (fret set) the copy can't be confirmed. The
		 * wait runs in the fault worker, under the mmap read lock: it
		 * serializes the SVM faults on the GPU. Fine for this
		 * experimental opt-in; batching and asynchronous completion are
		 * left for later.
		 */
		if (migrated && !fret)
			fret = nouveau_dmem_fence_confirm(&fence);

		/*
		 * Once the copy is confirmed, drop its DMA mappings before a
		 * source page can be mapped again for the GPU (if it isn't
		 * migrated after all). After an aborted copy the engine may
		 * still use them: they stay, read-only (DMA_TO_DEVICE), so
		 * mapping the page in place doesn't conflict with them.
		 */
		while (!fret && nr_dma--) {
			dma_unmap_page(drm->dev->dev, dma_info[nr_dma].dma_addr,
				       dma_info[nr_dma].size, DMA_TO_DEVICE);
		}

		/*
		 * Commit the migration only once the copy is confirmed. On abort
		 * the DMA mappings stay, and here they map the sources: keep a
		 * reference on each copied source folio, so a source restored by
		 * finalize can't be freed while the engine may still read it.
		 * The destination VRAM folios stay referenced as well, as the
		 * engine may still write them: their chunk can't be torn down
		 * then, so unbinding the device warns and waits. Migrate on fault
		 * is turned off after this.
		 */
		if (fret) {
			for (i = 0; i < npages; i++) {
				struct page *spage = migrate_pfn_to_page(migrate.src[i]);

				if (migrate.dst[i] && spage)
					folio_get(page_folio(spage));
			}
			nouveau_dmem_migrate_abort(drm, &migrate);
		}
		migrate_vma_pages(&migrate);

		/*
		 * Don't map destination pages that migrate_vma_pages() didn't
		 * migrate: finalize frees them and restores the source.
		 */
		for (i = 0; i < npages; i++) {
			if (!(migrate.src[i] & MIGRATE_PFN_MIGRATE))
				pfns[i] = NVIF_VMM_PFNMAP_V0_NONE;
		}

		mutex_lock(&svmm->mutex);
		if (fret) {
			/* Copy did not complete; don't map a half-copied page. */
			ret = -EIO;
		} else if (mmu_interval_read_retry(notifier, range.notifier_seq)) {
			ret = -EBUSY;
		} else {
			unsigned long map_addr = migrate.start;
			unsigned int page_shift = PAGE_SHIFT + order;

			/*
			 * If nothing migrated might still be able to mirror.
			 * In that case use the snapshot hmm_pfn.
			 * npages == 1 always today.
			 *
			 * A read-only device private page of ours is reported
			 * without HMM_PFN_WRITE even for a write fault, because
			 * hmm_range_fault() doesn't fault the caller's own device
			 * private pages. It is then mapped read-only and the GPU
			 * faults again, as with nouveau_range_fault(). That is
			 * pre-existing and needs a fix in hmm_range_fault().
			 */
			if (npages == 1 && !(pfns[0] & NVIF_VMM_PFNMAP_V0_V))
				pfns[0] = nouveau_dmem_hmm_pfn_to_map(hmm_pfn0,
						start, &map_addr, &page_shift,
						false);

			/*
			 * Nothing to map: leave the GPU mapping alone, the
			 * caller falls back to nouveau_range_fault().
			 */
			if (pfns[0] & NVIF_VMM_PFNMAP_V0_V) {
				/* On failure the caller falls back, then cancels */
				ret = __nouveau_pfns_map_locked(svmm, map_addr,
								pfns, n,
								page_shift);
				if (!ret) {
					*out_pfn0 = pfns[0];
					*out_addr = map_addr;
					*out_shift = page_shift;
				}
			}
		}
		mutex_unlock(&svmm->mutex);

		if (fret) {
			WRITE_ONCE(drm->dmem->fault_copy_failed, true);
			NV_ERROR(drm,
				 "svm: migrate copy did not complete (%d) for %lx-%lx, no more migrate on fault\n",
				 fret, start, end);
		}

		migrate_vma_finalize(&migrate);
unlock:
		mmap_read_unlock(mm);
		/* -EBUSY may come back without sleeping */
		cond_resched();
	} while (ret == -EBUSY && !time_after(jiffies, timeout));

	/* Nothing migrated or mappable in place, fallback to nouveau_range_fault(). */
	if (!ret && !(pfns[0] & NVIF_VMM_PFNMAP_V0_V))
		ret = -ENOENT;

	return ret;
}

int
nouveau_dmem_migrate_vma(struct nouveau_drm *drm,
			 struct nouveau_svmm *svmm,
			 struct vm_area_struct *vma,
			 unsigned long start,
			 unsigned long end)
{
	unsigned long npages = (end - start) >> PAGE_SHIFT;
	unsigned long max = npages;
	struct migrate_vma args = {
		.vma		= vma,
		.start		= start,
		.pgmap_owner	= drm->dev,
		.flags		= MIGRATE_VMA_SELECT_SYSTEM
				  | MIGRATE_VMA_SELECT_COMPOUND,
	};
	unsigned long i;
	u64 *pfns;
	int ret = -ENOMEM;
	struct nouveau_dmem_dma_info *dma_info;

	if (drm->dmem == NULL) {
		ret = -ENODEV;
		goto out;
	}

	if (IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE))
		if (max > (unsigned long)HPAGE_PMD_NR)
			max = (unsigned long)HPAGE_PMD_NR;

	args.src = kzalloc_objs(*args.src, max);
	if (!args.src)
		goto out;
	args.dst = kzalloc_objs(*args.dst, max);
	if (!args.dst)
		goto out_free_src;

	dma_info = kmalloc_objs(*dma_info, max);
	if (!dma_info)
		goto out_free_dst;

	pfns = nouveau_pfns_alloc(max);
	if (!pfns)
		goto out_free_dma;

	for (i = 0; i < npages; i += max) {
		if (args.start + (max << PAGE_SHIFT) > end)
			args.end = end;
		else
			args.end = args.start + (max << PAGE_SHIFT);

		/* Again per chunk: a concurrent bind may have cleared it */
		WRITE_ONCE(svmm->migrating, current);
		ret = migrate_vma_setup(&args);
		if (ret) {
			cmpxchg(&svmm->migrating, current, NULL);
			goto out_free_pfns;
		}

		if (args.cpages)
			nouveau_dmem_migrate_chunk(drm, svmm, &args, dma_info,
						   pfns);
		args.start = args.end;
	}
	cmpxchg(&svmm->migrating, current, NULL);

	ret = 0;
out_free_pfns:
	nouveau_pfns_free(pfns);
out_free_dma:
	kfree(dma_info);
out_free_dst:
	kfree(args.dst);
out_free_src:
	kfree(args.src);
out:
	return ret;
}
