// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright 2013 Red Hat Inc.
 *
 * Authors: Jérôme Glisse <jglisse@redhat.com>
 */
/*
 * Refer to include/linux/hmm.h for information about heterogeneous memory
 * management or HMM for short.
 */
#include <linux/pagewalk.h>
#include <linux/hmm.h>
#include <linux/hmm-dma.h>
#include <linux/init.h>
#include <linux/rmap.h>
#include <linux/swap.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/mmzone.h>
#include <linux/oom.h>
#include <linux/pagemap.h>
#include <linux/leafops.h>
#include <linux/hugetlb.h>
#include <linux/migrate.h>
#include <linux/memremap.h>
#include <linux/sched/mm.h>
#include <linux/jump_label.h>
#include <linux/dma-mapping.h>
#include <linux/pci-p2pdma.h>
#include <linux/mmu_notifier.h>
#include <linux/memory_hotplug.h>
#include <asm/tlbflush.h>

#include "internal.h"

struct hmm_vma_walk {
	struct mmu_notifier_range	mmu_range;
	/* Set once mmu_range is armed with mmu_notifier_invalidate_range_start() */
	bool				mmu_armed;
	struct vm_area_struct		*vma;
	struct hmm_range		*range;
	/* End of the range armed for migration, set when the vma is captured */
	unsigned long			end;
	unsigned long			last;
	/*
	 * For migration we need pte/pmd locked for the handle_* and
	 * prepare_* regions. While faulting we have to drop the locks
	 * and start again. ptelocked and pmdlocked hold the state
	 * and tell  if need to drop locks before faulting.
	 * ptl is the lock held for pte or pmd.
	 */
	bool				ptelocked;
	bool				pmdlocked;
	spinlock_t			*ptl;
	/* fault and lock drop related fields */
	bool				*mmlocked;
	unsigned long			fault_end;
	unsigned int			required_fault;
};

/*
 * Internal sentinel returned by walk callbacks when they need a page fault.
 * The callback stores end/required_fault in hmm_vma_walk; the outer loop
 * consumes the sentinel and never propagates it to the caller.
 */
#define HMM_FAULT_PENDING	-EAGAIN

/*
 * Internal sentinel returned by hmm_do_fault() when handle_mm_fault()
 * completes a page fault with the mmap lock dropped. hmm_do_fault() sets
 * *locked = false; the outer loop consumes the sentinel and never propagates
 * it to the caller.
 */
#define HMM_FAULT_UNLOCKED	-ENOLCK

/*
 * Internal results of hmm_vma_handle_migrate_prepare(), consumed by
 * hmm_vma_walk_pmd() and never propagated. Both mean the pte lock was
 * dropped: HMM_MIGRATE_REWALK after splitting a large folio, so the pmd
 * range is walked again; HMM_MIGRATE_SKIP when a large folio can't be
 * locked or split, so the rest of the pmd range is skipped (best effort).
 */
#define HMM_MIGRATE_REWALK	1
#define HMM_MIGRATE_SKIP	2

#define HMM_ASSERT_PTE_LOCKED(hmm_vma_walk, locked)		\
	WARN_ON_ONCE((hmm_vma_walk)->ptelocked != (locked))

#define HMM_ASSERT_PMD_LOCKED(hmm_vma_walk, locked)		\
	WARN_ON_ONCE((hmm_vma_walk)->pmdlocked != (locked))

#define HMM_ASSERT_UNLOCKED(hmm_vma_walk)			\
	WARN_ON_ONCE((hmm_vma_walk)->ptelocked ||		\
		     (hmm_vma_walk)->pmdlocked)

enum {
	HMM_NEED_FAULT = 1 << 0,
	HMM_NEED_WRITE_FAULT = 1 << 1,
	HMM_NEED_ALL_BITS = HMM_NEED_FAULT | HMM_NEED_WRITE_FAULT,
};

enum {
	/* These flags are carried from input-to-output */
	HMM_PFN_INOUT_FLAGS = HMM_PFN_DMA_MAPPED | HMM_PFN_P2PDMA |
			      HMM_PFN_P2PDMA_BUS,
};

/*
 * hmm_pfn_collected() - is this pfn entry prepared for migration ?
 * If collected the folio's refcount is increased and the folio
 * is locked.
 */
static inline bool hmm_pfn_collected(unsigned long hmm_pfn)
{
	return (hmm_pfn & (HMM_PFN_VALID | HMM_PFN_MIGRATE)) ==
		(HMM_PFN_VALID | HMM_PFN_MIGRATE);
}

/*
 * hmm_pfn_rollback_collected() - undoes the collection of hmm_pfn
 *
 * Note for total rollback the folio's refcount has to be put
 * and folio has to be unlocked.
 */
static inline unsigned long hmm_pfn_rollback_collected(unsigned long hmm_pfn)
{
	return hmm_pfn & ~(HMM_PFN_VALID | HMM_PFN_MIGRATE | HMM_PFN_COMPOUND);
}

static void hmm_vma_handle_migrate_prepare_rollback(const struct hmm_vma_walk *hmm_vma_walk,
						    unsigned long start,
						    unsigned long end,
						    unsigned long *hmm_pfn);

static int hmm_pfns_fill(unsigned long addr, unsigned long end,
			 struct hmm_vma_walk *hmm_vma_walk, unsigned long cpu_flags)
{
	struct hmm_range *range = hmm_vma_walk->range;
	unsigned long i = (addr - range->start) >> PAGE_SHIFT;
	enum migrate_vma_info minfo;
	bool migrate = false;

	minfo = hmm_select_migrate(range);
	if (cpu_flags != HMM_PFN_ERROR) {
		if (minfo && (vma_is_anonymous(hmm_vma_walk->vma))) {
			cpu_flags |= HMM_PFN_MIGRATE;
			migrate = true;
		}
	}

	hmm_vma_handle_migrate_prepare_rollback(hmm_vma_walk, addr, end, &range->hmm_pfns[i]);

	if (migrate && thp_migration_supported() &&
	    (minfo & MIGRATE_VMA_SELECT_COMPOUND) &&
	    IS_ALIGNED(addr, HPAGE_PMD_SIZE) &&
	    IS_ALIGNED(end, HPAGE_PMD_SIZE) &&
		end-addr == HPAGE_PMD_SIZE) {
		range->hmm_pfns[i] &= HMM_PFN_INOUT_FLAGS;
		range->hmm_pfns[i] |= cpu_flags | HMM_PFN_COMPOUND;
		addr += PAGE_SIZE;
		i++;
		cpu_flags = 0;
	}

	for (; addr < end; addr += PAGE_SIZE, i++) {
		range->hmm_pfns[i] &= HMM_PFN_INOUT_FLAGS;
		range->hmm_pfns[i] |= cpu_flags;
	}

	return 0;
}

/*
 * hmm_record_fault() - record a range that needs to be faulted in
 *
 * Called by the walk callbacks when they discover that part of the range
 * needs a page fault.  The callback records what to fault and returns
 * HMM_FAULT_PENDING; the outer loop in hmm_range_fault_locked() drops
 * back out of walk_page_range() and invokes handle_mm_fault() from a context
 * where no page-table or hugetlb_vma_lock is held.
 */
static int hmm_record_fault(unsigned long addr, unsigned long end,
			    unsigned int required_fault,
			    struct mm_walk *walk)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;

	WARN_ON_ONCE(!required_fault);
	HMM_ASSERT_UNLOCKED(hmm_vma_walk);
	hmm_vma_walk->last = addr;
	hmm_vma_walk->fault_end = end;
	hmm_vma_walk->required_fault = required_fault;
	return HMM_FAULT_PENDING;
}

static unsigned int hmm_pte_need_fault(const struct hmm_vma_walk *hmm_vma_walk,
				       unsigned long pfn_req_flags,
				       unsigned long cpu_flags)
{
	struct hmm_range *range = hmm_vma_walk->range;

	/*
	 * So we not only consider the individual per page request we also
	 * consider the default flags requested for the range. The API can
	 * be used 2 ways. The first one where the HMM user coalesces
	 * multiple page faults into one request and sets flags per pfn for
	 * those faults. The second one where the HMM user wants to pre-
	 * fault a range with specific flags. For the latter one it is a
	 * waste to have the user pre-fill the pfn arrays with a default
	 * flags value.
	 */
	pfn_req_flags &= range->pfn_flags_mask;
	pfn_req_flags |= range->default_flags;

	/* We aren't ask to do anything ... */
	if (!(pfn_req_flags & HMM_PFN_REQ_FAULT))
		return 0;

	/* Need to write fault ? */
	if ((pfn_req_flags & HMM_PFN_REQ_WRITE) &&
	    !(cpu_flags & HMM_PFN_WRITE))
		return HMM_NEED_FAULT | HMM_NEED_WRITE_FAULT;

	/* If CPU page table is not valid then we need to fault */
	if (!(cpu_flags & HMM_PFN_VALID))
		return HMM_NEED_FAULT;
	return 0;
}

static unsigned int
hmm_range_need_fault(const struct hmm_vma_walk *hmm_vma_walk,
		     const unsigned long hmm_pfns[], unsigned long npages,
		     unsigned long cpu_flags)
{
	struct hmm_range *range = hmm_vma_walk->range;
	unsigned int required_fault = 0;
	unsigned long i;

	/*
	 * If the default flags do not request to fault pages, and the mask does
	 * not allow for individual pages to be faulted, then
	 * hmm_pte_need_fault() will always return 0.
	 */
	if (!((range->default_flags | range->pfn_flags_mask) &
	      HMM_PFN_REQ_FAULT))
		return 0;

	for (i = 0; i < npages; ++i) {
		required_fault |= hmm_pte_need_fault(hmm_vma_walk, hmm_pfns[i],
						     cpu_flags);
		if (required_fault == HMM_NEED_ALL_BITS)
			return required_fault;
	}
	return required_fault;
}

static int hmm_vma_walk_hole(unsigned long addr, unsigned long end,
			     __always_unused int depth, struct mm_walk *walk)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	unsigned int required_fault;
	unsigned long i, npages;
	unsigned long *hmm_pfns;

	i = (addr - range->start) >> PAGE_SHIFT;
	npages = (end - addr) >> PAGE_SHIFT;
	hmm_pfns = &range->hmm_pfns[i];
	required_fault =
		hmm_range_need_fault(hmm_vma_walk, hmm_pfns, npages, 0);
	if (!walk->vma) {
		if (required_fault || hmm_select_migrate(range))
			return -EFAULT;
		return hmm_pfns_fill(addr, end, hmm_vma_walk, HMM_PFN_ERROR);
	}
	if (required_fault) {
		if (hmm_vma_walk->pmdlocked) {
			spin_unlock(hmm_vma_walk->ptl);
			hmm_vma_walk->pmdlocked = false;
		}
		/* Entries collected from a vanished page table are gone */
		hmm_vma_handle_migrate_prepare_rollback(hmm_vma_walk, addr, end,
							hmm_pfns);
		return hmm_record_fault(addr, end, required_fault, walk);
	}
	return hmm_pfns_fill(addr, end, hmm_vma_walk, 0);
}

static inline unsigned long hmm_pfn_flags_order(unsigned long order)
{
	return order << HMM_PFN_ORDER_SHIFT;
}

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
static inline unsigned long pmd_to_hmm_pfn_flags(struct hmm_range *range,
						 pmd_t pmd)
{
	if (pmd_protnone(pmd))
		return 0;
	return (pmd_write(pmd) ? (HMM_PFN_VALID | HMM_PFN_WRITE) :
				 HMM_PFN_VALID) |
	       hmm_pfn_flags_order(PMD_SHIFT - PAGE_SHIFT);
}

static int hmm_vma_handle_pmd(struct mm_walk *walk, unsigned long addr,
			      unsigned long end, unsigned long hmm_pfns[],
			      pmd_t pmd)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	unsigned long pfn, npages, i;
	unsigned int required_fault;
	unsigned long cpu_flags;

	npages = (end - addr) >> PAGE_SHIFT;
	cpu_flags = pmd_to_hmm_pfn_flags(range, pmd);
	required_fault =
		hmm_range_need_fault(hmm_vma_walk, hmm_pfns, npages, cpu_flags);
	/* Entries collected from a vanished page table are gone */
	hmm_vma_handle_migrate_prepare_rollback(hmm_vma_walk, addr,
						end, hmm_pfns);
	if (required_fault) {
		if (hmm_vma_walk->pmdlocked) {
			spin_unlock(hmm_vma_walk->ptl);
			hmm_vma_walk->pmdlocked = false;
		}
		return hmm_record_fault(addr, end, required_fault, walk);
	}

	pfn = pmd_pfn(pmd) + ((addr & ~PMD_MASK) >> PAGE_SHIFT);
	for (i = 0; addr < end; addr += PAGE_SIZE, i++, pfn++) {
		hmm_pfns[i] &= HMM_PFN_INOUT_FLAGS;
		hmm_pfns[i] |= pfn | cpu_flags;
	}
	return 0;
}
#else /* CONFIG_TRANSPARENT_HUGEPAGE */
/* stub to allow the code below to compile */
int hmm_vma_handle_pmd(struct mm_walk *walk, unsigned long addr,
		unsigned long end, unsigned long hmm_pfns[], pmd_t pmd);
#endif /* CONFIG_TRANSPARENT_HUGEPAGE */

static inline unsigned long pte_to_hmm_pfn_flags(struct hmm_range *range,
						 pte_t pte)
{
	if (pte_none(pte) || !pte_present(pte) || pte_protnone(pte))
		return 0;
	return pte_write(pte) ? (HMM_PFN_VALID | HMM_PFN_WRITE) : HMM_PFN_VALID;
}

static int hmm_vma_handle_pte(struct mm_walk *walk, unsigned long addr,
			      unsigned long end, pmd_t *pmdp, pte_t *ptep,
			      unsigned long *hmm_pfn)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	unsigned int required_fault;
	unsigned long cpu_flags;
	pte_t pte = ptep_get(ptep);
	uint64_t pfn_req_flags = *hmm_pfn;
	uint64_t new_pfn_flags = 0;

	/*
	 * Any other marker than a UFFD WP marker will result in a fault error
	 * that will be correctly handled, so we need only check for UFFD WP
	 * here.
	 */
	if (pte_none(pte) || pte_is_uffd_wp_marker(pte)) {
		required_fault =
			hmm_pte_need_fault(hmm_vma_walk, pfn_req_flags, 0);
		if (required_fault)
			goto fault;
		goto out;
	}

	if (!pte_present(pte)) {
		const softleaf_t entry = softleaf_from_pte(pte);

		/*
		 * Our own migration entry, collected earlier in this walk:
		 * keep the collected pfn, don't fault or roll it back.
		 */
		if (softleaf_is_migration(entry) && hmm_select_migrate(range) &&
		    hmm_pfn_collected(*hmm_pfn) &&
		    hmm_pfn_to_page(*hmm_pfn) == softleaf_to_page(entry))
			return 0;

		/*
		 * Don't fault in device private pages owned by the caller,
		 * just report the PFN.
		 */
		if (softleaf_is_device_private(entry) &&
		    page_pgmap(softleaf_to_page(entry))->owner ==
		    range->dev_private_owner) {
			cpu_flags = HMM_PFN_VALID;
			if (softleaf_is_device_private_write(entry))
				cpu_flags |= HMM_PFN_WRITE;
			new_pfn_flags = softleaf_to_pfn(entry) | cpu_flags;
			goto out;
		}

		required_fault =
			hmm_pte_need_fault(hmm_vma_walk, pfn_req_flags, 0);
		if (!required_fault)
			goto out;

		if (softleaf_is_swap(entry))
			goto fault;

		if (softleaf_is_device_private(entry))
			goto fault;

		if (softleaf_is_device_exclusive(entry))
			goto fault;

		if (softleaf_is_migration(entry)) {
			/*
			 * Someone else's migration. When migrating, don't wait
			 * for it: we may hold collected folios it waits for.
			 * Leave the entry uncollected (best effort).
			 */
			if (hmm_select_migrate(range))
				goto out;
			HMM_ASSERT_UNLOCKED(hmm_vma_walk);
			pte_unmap(ptep);
			hmm_vma_walk->last = addr;
			migration_entry_wait(walk->mm, pmdp, addr);
			return -EBUSY;
		}

		/* Report error for everything else */

		if (hmm_vma_walk->ptelocked) {
			lazy_mmu_mode_disable();
			pte_unmap_unlock(ptep, hmm_vma_walk->ptl);
			hmm_vma_walk->ptelocked = false;
		} else {
			pte_unmap(ptep);
		}

		return -EFAULT;
	}

	cpu_flags = pte_to_hmm_pfn_flags(range, pte);
	required_fault =
		hmm_pte_need_fault(hmm_vma_walk, pfn_req_flags, cpu_flags);
	if (required_fault)
		goto fault;

	/*
	 * Since each architecture defines a struct page for the zero page, just
	 * fall through and treat it like a normal page.
	 */
	if (!vm_normal_page(walk->vma, addr, pte) &&
	    !is_zero_pfn(pte_pfn(pte))) {
		if (hmm_pte_need_fault(hmm_vma_walk, pfn_req_flags, 0)) {
			if (hmm_vma_walk->ptelocked) {
				lazy_mmu_mode_disable();
				pte_unmap_unlock(ptep, hmm_vma_walk->ptl);
				hmm_vma_walk->ptelocked = false;
			} else {
				pte_unmap(ptep);
			}

			return -EFAULT;
		}
		new_pfn_flags = HMM_PFN_ERROR;
		goto out;
	}

	new_pfn_flags = pte_pfn(pte) | cpu_flags;
out:
	hmm_vma_handle_migrate_prepare_rollback(hmm_vma_walk, addr,
						addr + PAGE_SIZE,
						hmm_pfn);
	*hmm_pfn = (*hmm_pfn & HMM_PFN_INOUT_FLAGS) | new_pfn_flags;
	return 0;

fault:
	if (hmm_vma_walk->ptelocked) {
		lazy_mmu_mode_disable();
		pte_unmap_unlock(ptep, hmm_vma_walk->ptl);
		hmm_vma_walk->ptelocked = false;
	} else {
		pte_unmap(ptep);
	}
	/*
	 * This pte needs a fault, so it is not our migration entry: a pfn
	 * collected here earlier is gone, roll it back before faulting.
	 */
	hmm_vma_handle_migrate_prepare_rollback(hmm_vma_walk, addr,
						addr + PAGE_SIZE, hmm_pfn);
	/*
	 * Fault any virtual address we were asked to fault. When migrating,
	 * only this page: later ptes may be our own migration entries or
	 * caller owned device private pages, which must not be faulted.
	 */
	if (hmm_select_migrate(range))
		end = addr + PAGE_SIZE;
	return hmm_record_fault(addr, end, required_fault, walk);
}

#ifdef CONFIG_ARCH_HAS_PMD_SOFTLEAVES
static int hmm_vma_handle_absent_pmd(struct mm_walk *walk, unsigned long start,
				     unsigned long end, unsigned long *hmm_pfns,
				     pmd_t pmd)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	unsigned long npages = (end - start) >> PAGE_SHIFT;
	const softleaf_t entry = softleaf_from_pmd(pmd);
	unsigned long addr = start;
	unsigned int required_fault;

	if (softleaf_is_device_private(entry) &&
	    softleaf_to_folio(entry)->pgmap->owner ==
	    range->dev_private_owner) {
		unsigned long cpu_flags = HMM_PFN_VALID |
			hmm_pfn_flags_order(PMD_SHIFT - PAGE_SHIFT);
		unsigned long pfn = softleaf_to_pfn(entry) +
			((start & ~PMD_MASK) >> PAGE_SHIFT);
		unsigned long i;

		if (softleaf_is_device_private_write(entry))
			cpu_flags |= HMM_PFN_WRITE;

		hmm_vma_handle_migrate_prepare_rollback(hmm_vma_walk,
							start, end,
							hmm_pfns);
		/*
		 * Fully populate the PFN list though subsequent PFNs could be
		 * inferred, because drivers which are not yet aware of large
		 * folios probably do not support sparsely populated PFN lists.
		 */
		for (i = 0; addr < end; addr += PAGE_SIZE, i++, pfn++) {
			hmm_pfns[i] &= HMM_PFN_INOUT_FLAGS;
			hmm_pfns[i] |= pfn | cpu_flags;
		}

		return 0;
	}

	required_fault = hmm_range_need_fault(hmm_vma_walk, hmm_pfns,
					      npages, 0);
	if (required_fault) {
		if (softleaf_is_device_private(entry)) {
			if (hmm_vma_walk->pmdlocked) {
				spin_unlock(hmm_vma_walk->ptl);
				hmm_vma_walk->pmdlocked = false;
			}
			/* Entries collected from a vanished page table are gone */
			hmm_vma_handle_migrate_prepare_rollback(hmm_vma_walk,
								addr, end,
								hmm_pfns);
			return hmm_record_fault(addr, end, required_fault, walk);
		}
		else
			return -EFAULT;
	}

	return hmm_pfns_fill(start, end, hmm_vma_walk, HMM_PFN_ERROR);
}
#else
static int hmm_vma_handle_absent_pmd(struct mm_walk *walk, unsigned long start,
				     unsigned long end, unsigned long *hmm_pfns,
				     pmd_t pmd)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	unsigned long npages = (end - start) >> PAGE_SHIFT;

	if (hmm_range_need_fault(hmm_vma_walk, hmm_pfns, npages, 0))
		return -EFAULT;
	return hmm_pfns_fill(start, end, hmm_vma_walk, HMM_PFN_ERROR);
}
#endif  /* CONFIG_ARCH_HAS_PMD_SOFTLEAVES */

#ifdef CONFIG_DEVICE_MIGRATION
/**
 * __hmm_migrate_split_folio() - split a locked folio for migration
 * @folio: the folio to split, locked and referenced by the caller
 * @fault_page: fault page if any
 *
 * The fault folio is split at @fault_page, so the caller's lock and reference
 * stay on the folio containing @fault_page. For any other folio our lock and
 * reference are dropped, whether or not the split succeeds.
 *
 * Return: 0 on success, or the split_huge_page() / split_folio() error.
 */
static int __hmm_migrate_split_folio(struct folio *folio,
				     struct page *fault_page)
{
	int ret;

	if (fault_page && folio == page_folio(fault_page))
		return split_huge_page(fault_page);

	/* Found large under the page table lock and locked since: still large */
	ret = folio_test_large(folio) ? split_folio(folio) : 0;
	folio_unlock(folio);
	folio_put(folio);
	return ret;
}

/**
 * hmm_migrate_split_folio() - drop the pte lock and split a THP folio
 * @folio: the folio to split
 * @fault_page: struct page associated with the fault if any
 * @hmm_vma_walk: walk in progress
 * @ptep: pte_t * for unmap and unlock ptl
 *
 * Always drops the pte lock associated with @ptep.
 *
 * Return: 0 on success, -EBUSY if the folio is locked by someone else, or the
 * split_huge_page() / split_folio() error.
 */
static int hmm_migrate_split_folio(struct folio *folio,
				   struct page *fault_page,
				   struct hmm_vma_walk *hmm_vma_walk,
				   pte_t *ptep)
{
	struct folio *fault_folio = fault_page ? page_folio(fault_page) : NULL;
	bool locked = true;

	/*
	 * Take the reference while still holding the PTE lock, so the folio
	 * cannot be freed once the lock is dropped. As at collection, only
	 * trylock: other collected folios may be held locked, so sleeping
	 * here could deadlock. A busy folio is just not migrated. The fault
	 * folio is already referenced and locked by do_swap_page().
	 */
	if (folio != fault_folio) {
		folio_get(folio);
		locked = folio_trylock(folio);
	}

	lazy_mmu_mode_disable();
	pte_unmap_unlock(ptep, hmm_vma_walk->ptl);
	hmm_vma_walk->ptelocked = false;

	if (!locked) {
		folio_put(folio);
		return -EBUSY;
	}

	return __hmm_migrate_split_folio(folio, fault_page);
}

/*
 * Due to dropping ptl locks for splitting for instance, would we
 * overwrite already collected pfns? This could happen when pmd
 * pointing to a page table has vanished and been replaced with
 * a leaf pmd, or another page table. In that case unref and unlock
 * the folios, the pfns of which were collected from the disappeared
 * page tables.
 *
 * Migrate mode drives fault/migration requests only via range->default_flags.
 * (HMM_PFN_VALID | HMM_PFN_MIGRATE) denotes a collected entry and can safely
 * be cleared from hmm_pfn[].
 *
 * Rollback is only needed for entries the walk visits again, where a stale
 * marker would be mistaken for our own migration entry. Collected entries
 * that are not revisited stay marked, and the caller's migrate_vma_pages()
 * and migrate_vma_finalize() release them even if their migration ptes
 * vanished meanwhile.
 */
static void hmm_vma_handle_migrate_prepare_rollback(const struct hmm_vma_walk *hmm_vma_walk,
						    unsigned long start,
						    unsigned long end,
						    unsigned long *hmm_pfn)
{
	struct hmm_range *range = hmm_vma_walk->range;
	struct migrate_vma *migrate = range->migrate;
	struct folio *fault_folio;
	enum migrate_vma_info minfo;
	struct folio *folio;
	unsigned long i;

	minfo = hmm_select_migrate(range);
	if (!minfo)
		return;

	fault_folio = migrate->fault_page ?
		page_folio(migrate->fault_page) : NULL;

	for (i = 0; start < end; start += PAGE_SIZE, i++) {
		if (hmm_pfn_collected(hmm_pfn[i])) {
			folio = page_folio(hmm_pfn_to_page(hmm_pfn[i]));
			if (folio != fault_folio)
				folio_unlock(folio);
			folio_put(folio);
			hmm_pfn[i] = hmm_pfn_rollback_collected(hmm_pfn[i]);
		}
	}
}

/*
 * Collected folios stay locked while hmm_range_fault() faults other pages
 * of the range. When faulting, collect only the fault folio and folios
 * mapped by this process alone (PageAnonExclusive): a shared folio can be
 * reached by another faulting walk, which would sleep on our lock while we
 * sleep on its. A write fault breaks the sharing first, so only read faults
 * on still shared pages (after fork, or KSM) leave them in place: a rare,
 * deliberate trade-off.
 *
 * An exclusive folio is reachable only through our migration entry, and
 * waits on those can't form a cycle: a walk stops when it records a fault
 * and leaves other walks' entries alone, so every wait goes to a walk that
 * checked later.
 */
static bool hmm_migrate_collectable(const struct hmm_range *range,
				    struct page *page,
				    struct folio *fault_folio)
{
	if (!(range->default_flags & HMM_PFN_REQ_FAULT))
		return true;
	return page_folio(page) == fault_folio || PageAnonExclusive(page);
}

static int hmm_vma_handle_migrate_prepare_pmd(const struct mm_walk *walk,
					      pmd_t *pmdp,
					      unsigned long start,
					      unsigned long end,
					      unsigned long *hmm_pfn)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	struct migrate_vma *migrate = range->migrate;
	struct folio *fault_folio = NULL;
	enum migrate_vma_info minfo;
	struct folio *folio;
	unsigned long i;
	pmd_t pmd;
	int r;

	/* Do we want to migrate at all? */
	minfo = hmm_select_migrate(range);
	if (!minfo)
		return 0;

	HMM_ASSERT_PMD_LOCKED(hmm_vma_walk, true);

	fault_folio = migrate->fault_page ?
		page_folio(migrate->fault_page) : NULL;

	/*
	 * The caller holds the pmd lock and found a huge or device private
	 * pmd; none and migration entries it handles itself.
	 */
	pmd = pmdp_get(pmdp);

	/* Like at the pte level, NUMA hinting (protnone) pmds are migrated */
	if (!(hmm_pfn[0] & HMM_PFN_VALID) &&
	    !(pmd_trans_huge(pmd) && pmd_protnone(pmd)))
		goto out;

	if (pmd_trans_huge(pmd)) {
		folio = pmd_folio(pmd);
		/* Like at the pte level */
		if (folio_is_device_coherent(folio)) {
			if (!(minfo & MIGRATE_VMA_SELECT_DEVICE_COHERENT) ||
			    folio->pgmap->owner != migrate->pgmap_owner)
				goto out;
		} else {
			if (!(minfo & MIGRATE_VMA_SELECT_SYSTEM))
				goto out;
			if (is_huge_zero_folio(folio)) {
				/* See the pte level: keep a uffd-protected zero page */
				if (userfaultfd_protected(walk->vma) &&
				    pmd_uffd(pmd))
					goto out;
				return hmm_pfns_fill(start, end, hmm_vma_walk, 0);
			}
		}
		/* Only anonymous memory, as at the pte level */
		if (!folio_test_anon(folio))
			goto out;
		if (!hmm_migrate_collectable(range, folio_page(folio, 0),
					     fault_folio))
			goto out;

	} else if (!pmd_present(pmd)) {
		const softleaf_t entry = softleaf_from_pmd(pmd);

		if (!softleaf_is_device_private(entry))
			goto out;

		if (!(minfo & MIGRATE_VMA_SELECT_DEVICE_PRIVATE))
			goto out;

		folio = softleaf_to_folio(entry);
		if (folio->pgmap->owner != migrate->pgmap_owner)
			goto out;
		if (!hmm_migrate_collectable(range, folio_page(folio, 0),
					     fault_folio))
			goto out;
	} else {
		VM_WARN_ON_ONCE(1);
		goto out;
	}

	folio_get(folio);

	/* Can't lock it: not migrated, the valid pfns stay as reported */
	if (folio != fault_folio && unlikely(!folio_trylock(folio))) {
		folio_put(folio);
		return 0;
	}

	/* Swapcache folio still referenced elsewhere: see the pte level */
	if ((range->default_flags & HMM_PFN_REQ_FAULT) &&
	    folio_test_swapcache(folio) && !folio_free_swap(folio)) {
		if (folio != fault_folio)
			folio_unlock(folio);
		folio_put(folio);
		return 0;
	}

	if (thp_migration_supported() &&
	    (minfo & MIGRATE_VMA_SELECT_COMPOUND) &&
	    (IS_ALIGNED(start, HPAGE_PMD_SIZE) &&
	     IS_ALIGNED(end, HPAGE_PMD_SIZE))) {
		struct page_vma_mapped_walk pvmw = {
			.ptl = hmm_vma_walk->ptl,
			.address = start,
			.pmd = pmdp,
			.vma = walk->vma,
		};
		bool writable = pmd_trans_huge(pmd) && pmd_write(pmd);

		hmm_pfn[0] |= HMM_PFN_MIGRATE | HMM_PFN_COMPOUND;

		r = set_pmd_migration_entry(&pvmw, folio_page(folio, 0));
		if (r) {
			hmm_pfn[0] &= ~(HMM_PFN_MIGRATE | HMM_PFN_COMPOUND);
			goto split;	/* fall back to splitting the pmd */
		}
		/* Collected; a protnone pmd was not reported valid before */
		hmm_pfn[0] |= HMM_PFN_VALID;
		if (writable)
			hmm_pfn[0] |= HMM_PFN_WRITE;
		for (i = 1, start += PAGE_SIZE; start < end; start += PAGE_SIZE, i++)
			hmm_pfn[i] &= HMM_PFN_INOUT_FLAGS;

	} else {
		goto split;		/* fall back to splitting the pmd */
	}

out:
	return 0;

split:
	spin_unlock(hmm_vma_walk->ptl);
	hmm_vma_walk->pmdlocked = false;

	/*
	 * folio_get() above took an extra reference. For the fault folio the
	 * caller still holds a reference and the lock, which is the
	 * precondition of __hmm_migrate_split_folio(), so drop the extra one.
	 */
	if (folio == fault_folio)
		folio_put(folio);

	/* Split failed: not migrated, the valid pfns stay as reported */
	if (__hmm_migrate_split_folio(folio, migrate->fault_page))
		return 0;

	/* Re-walked as PTEs from start: drop the pmd-level output */
	for (i = 0; i < (end - start) >> PAGE_SHIFT; i++)
		hmm_pfn[i] &= HMM_PFN_INOUT_FLAGS;

	hmm_vma_walk->last = start;
	return -EBUSY;
}

/*
 * Install migration entries if migration requested, either from fault
 * or migrate paths.
 */
static int hmm_vma_handle_migrate_prepare(const struct mm_walk *walk,
					  pmd_t *pmdp,
					  pte_t *ptep,
					  unsigned long addr,
					  unsigned long *hmm_pfn,
					  bool *unmapped)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	struct migrate_vma *migrate = range->migrate;
	struct mm_struct *mm = walk->vma->vm_mm;
	struct folio *fault_folio = NULL;
	enum migrate_vma_info minfo;
	struct dev_pagemap *pgmap;
	bool anon_exclusive;
	struct folio *folio;
	unsigned long pfn;
	struct page *page;
	softleaf_t entry;
	pte_t pte, swp_pte;
	bool writable = false;

	/* Do we want to migrate at all? */
	minfo = hmm_select_migrate(range);
	if (!minfo)
		return 0;

	HMM_ASSERT_PTE_LOCKED(hmm_vma_walk, true);

	fault_folio = migrate->fault_page ?
		page_folio(migrate->fault_page) : NULL;

	pte = ptep_get(ptep);

	if (pte_none(pte)) {
		if (vma_is_anonymous(walk->vma)) {
			*hmm_pfn &= HMM_PFN_INOUT_FLAGS;
			*hmm_pfn |= HMM_PFN_MIGRATE;
			goto out;
		}
	}

	/*
	 * NUMA hinting (protnone) entries are not reported valid, but the
	 * page can still be migrated as is.
	 */
	if (!(hmm_pfn[0] & HMM_PFN_VALID) &&
	    !(pte_present(pte) && pte_protnone(pte)))
		goto out;

	if (!pte_present(pte)) {
		/*
		 * Only care about unaddressable device page special
		 * page table entry. Other special swap entries are not
		 * migratable, and we ignore regular swapped page.
		 */
		entry = softleaf_from_pte(pte);
		if (!softleaf_is_device_private(entry))
			goto out;

		if (!(minfo & MIGRATE_VMA_SELECT_DEVICE_PRIVATE))
			goto out;

		page = softleaf_to_page(entry);
		folio = page_folio(page);
		if (folio->pgmap->owner != migrate->pgmap_owner)
			goto out;

		pfn = page_to_pfn(page);
		if (softleaf_is_device_private_write(entry))
			writable = true;
	} else {
		pfn = pte_pfn(pte);
		if (is_zero_pfn(pfn) &&
		    (minfo & MIGRATE_VMA_SELECT_SYSTEM)) {
			/* Like pte_none(): only anonymous memory can be populated */
			if (!vma_is_anonymous(walk->vma))
				goto out;
			/* Nothing carries the uffd state of the zero page over */
			if (userfaultfd_protected(walk->vma) && pte_uffd(pte))
				goto out;
			*hmm_pfn &= HMM_PFN_INOUT_FLAGS;
			*hmm_pfn |= HMM_PFN_MIGRATE;
			goto out;
		}
		page = vm_normal_page(walk->vma, addr, pte);
		if (page && !is_zone_device_page(page) &&
		    !(minfo & MIGRATE_VMA_SELECT_SYSTEM)) {
			goto out;
		} else if (page && is_device_coherent_page(page)) {
			pgmap = page_pgmap(page);

			if (!(minfo &
			      MIGRATE_VMA_SELECT_DEVICE_COHERENT) ||
			    pgmap->owner != migrate->pgmap_owner)
				goto out;
		}

		folio = page ? page_folio(page) : NULL;
		/*
		 * Only anonymous memory can be migrated to device memory.
		 * Check before splitting.
		 */
		if (!folio || !folio_test_anon(folio))
			goto out;

		writable = pte_write(pte);
	}

	if (!hmm_migrate_collectable(range, page, fault_folio))
		goto out;
	if (folio_test_large(folio)) {
		int ret;

		ret = hmm_migrate_split_folio(folio, migrate->fault_page,
					      hmm_vma_walk, ptep);
		if (ret)
			goto out_skip;
		return HMM_MIGRATE_REWALK;
	}

	/*
	 * By getting a reference on the folio we pin it and that blocks
	 * any kind of migration. Side effect is that it "freezes" the
	 * pte.
	 *
	 * We drop this reference after isolating the folio from the lru
	 * for non device folio (device folio are not on the lru and thus
	 * can't be dropped from it).
	 */
	folio = page_folio(page);
	folio_get(folio);

	/*
	 * We rely on folio_trylock() to avoid deadlock between
	 * concurrent migrations where each is waiting on the others
	 * folio lock. If we can't immediately lock the folio we fail this
	 * migration as it is only best effort anyway.
	 *
	 * If we can lock the folio it's safe to set up a migration entry
	 * now. In the common case where the folio is mapped once in a
	 * single process setting up the migration entry now is an
	 * optimisation to avoid walking the rmap later with
	 * try_to_migrate().
	 */

	if (fault_folio == folio || folio_trylock(folio)) {
		/*
		 * When faulting, a swapcache folio still referenced by other
		 * swap entries isn't collected: faulting one of those entries
		 * later in the walk, with no retry allowed, would block on the
		 * lock we hold. It couldn't be migrated anyway (see
		 * __migrate_device_pages()). Without faulting the swap cache is
		 * left alone here and freed only when the folio is migrated.
		 */
		if ((range->default_flags & HMM_PFN_REQ_FAULT) &&
		    folio_test_swapcache(folio) && !folio_free_swap(folio)) {
			if (fault_folio != folio)
				folio_unlock(folio);
			folio_put(folio);
			goto out;
		}

		/*
		 * rmap_walk_ksm() may not find this pte to restore the
		 * migration entry later.
		 */
		if (folio_test_ksm(folio)) {
			if (fault_folio != folio)
				folio_unlock(folio);
			folio_put(folio);
			goto out;
		}

		anon_exclusive = folio_test_anon(folio) &&
			PageAnonExclusive(page);

		if (pte_present(pte))
			flush_cache_page(walk->vma, addr, pfn);

		if (anon_exclusive) {
			pte = ptep_clear_flush(walk->vma, addr, ptep);

			if (folio_try_share_anon_rmap_pte(folio, page)) {
				set_pte_at(mm, addr, ptep, pte);
				if (fault_folio != folio)
					folio_unlock(folio);
				folio_put(folio);
				goto out;
			}
		} else {
			pte = ptep_get_and_clear(mm, addr, ptep);
		}

		if (pte_present(pte) && pte_dirty(pte))
			folio_mark_dirty(folio);

		/* Setup special migration page table entry */
		if (writable)
			entry = make_writable_migration_entry(pfn);
		else if (anon_exclusive)
			entry = make_readable_exclusive_migration_entry(pfn);
		else
			entry = make_readable_migration_entry(pfn);

		if (pte_present(pte)) {
			if (pte_young(pte))
				entry = make_migration_entry_young(entry);
			if (pte_dirty(pte))
				entry = make_migration_entry_dirty(entry);
		}

		swp_pte = swp_entry_to_pte(entry);
		if (pte_present(pte)) {
			if (pte_soft_dirty(pte))
				swp_pte = pte_swp_mksoft_dirty(swp_pte);
			if (pte_uffd(pte))
				swp_pte = pte_swp_mkuffd(swp_pte);
		} else {
			if (pte_swp_soft_dirty(pte))
				swp_pte = pte_swp_mksoft_dirty(swp_pte);
			if (pte_swp_uffd(pte))
				swp_pte = pte_swp_mkuffd(swp_pte);
		}

		set_pte_at(mm, addr, ptep, swp_pte);
		folio_remove_rmap_pte(folio, page, walk->vma);
		folio_put(folio);
		*hmm_pfn |= HMM_PFN_VALID | HMM_PFN_MIGRATE;
		if (writable)
			*hmm_pfn |= HMM_PFN_WRITE;
		if (pte_present(pte))
			*unmapped = true;
	} else {
		folio_put(folio);
	}
out:
	return 0;
out_skip:
	/* Lock or split failed: the caller skips the rest of the pmd (best effort) */
	return HMM_MIGRATE_SKIP;
}

#else
static void hmm_vma_handle_migrate_prepare_rollback(const struct hmm_vma_walk *hmm_vma_walk,
						    unsigned long start,
						    unsigned long end,
						    unsigned long *hmm_pfn)
{
}

static int hmm_vma_handle_migrate_prepare_pmd(const struct mm_walk *walk,
					      pmd_t *pmdp,
					      unsigned long start,
					      unsigned long end,
					      unsigned long *hmm_pfn)
{
	return 0;
}

static int hmm_vma_handle_migrate_prepare(const struct mm_walk *walk,
					  pmd_t *pmdp,
					  pte_t *ptep,
					  unsigned long addr,
					  unsigned long *hmm_pfn,
					  bool *unmapped)
{
	return 0;
}

#endif

static int hmm_vma_capture_migrate_range(unsigned long start,
					 unsigned long end,
					 struct mm_walk *walk)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	struct vm_area_struct *vma = walk->vma;

	if (!hmm_select_migrate(range))
		return 0;

	if (!hmm_vma_walk->vma) {
		/*
		 * Only vmas migrate_vma_setup() handles: mm backed, not
		 * hugetlb or DAX. Shadow stacks are refused too, so that no
		 * device gets a writable copy of one.
		 */
		if (!vma_is_mm_backed(vma) || vma_is_hugetlb(vma) ||
		    vma_is_dax(vma) ||
		    vma_test_single_mask(vma, VMA_SHADOW_STACK))
			return -EINVAL;
		/*
		 * migrate_vma covers the whole range and indexes src[] from
		 * range->start, so a single vma must cover the whole range.
		 */
		if (vma->vm_start > range->start ||
		    vma->vm_end < range->end)
			return -ERANGE;
		hmm_vma_walk->vma = vma;
		hmm_vma_walk->end = end;
	}

	/*
	 * The invalidation is closed before faulting, see
	 * hmm_range_fault_locked(), so (re)open it for each walk. Only over
	 * what is still to be walked: an earlier walk handled the range below
	 * start, and its entries are not changed again.
	 */
	if (!hmm_vma_walk->mmu_armed) {
		mmu_notifier_range_init_owner(&hmm_vma_walk->mmu_range, MMU_NOTIFY_MIGRATE, 0,
					      walk->vma->vm_mm, start,
					      hmm_vma_walk->end, range->dev_private_owner);
		mmu_notifier_invalidate_range_start(&hmm_vma_walk->mmu_range);
		hmm_vma_walk->mmu_armed = true;
	}

	return 0;
}

static void hmm_vma_migrate_disarm(struct hmm_vma_walk *hmm_vma_walk)
{
	if (hmm_vma_walk->mmu_armed) {
		mmu_notifier_invalidate_range_end(&hmm_vma_walk->mmu_range);
		hmm_vma_walk->mmu_armed = false;
	}
}

static void hmm_vma_post_range_fault(struct hmm_vma_walk *hmm_vma_walk)
{
	struct hmm_range *range = hmm_vma_walk->range;

	/*
	 * The migrate_vma path has the following initialized. For the fault
	 * path fill them in, also when the walk failed before capturing the
	 * vma, so migrate_hmm_range_setup() always sees the range.
	 */
	if (hmm_select_migrate(range) && range->notifier)
		hmm_fill_migrate_vma(range,
				     hmm_vma_walk->vma,
				     range->start, range->end);
	hmm_vma_migrate_disarm(hmm_vma_walk);
}

static int hmm_vma_walk_pmd(pmd_t *pmdp,
			    unsigned long start,
			    unsigned long end,
			    struct mm_walk *walk)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	unsigned long npages = (end - start) >> PAGE_SHIFT;
	struct mm_struct *mm = walk->vma->vm_mm;
	unsigned long *hmm_pfns, *hmm_pfns_start;
	enum migrate_vma_info minfo;
	unsigned long addr = start;
	bool unmapped = false;
	unsigned long i;
	pte_t *ptep;
	pmd_t pmd;
	int r = 0;

	minfo = hmm_select_migrate(range);
	hmm_pfns_start = &range->hmm_pfns[(start - range->start) >> PAGE_SHIFT];
again:
	hmm_pfns = &range->hmm_pfns[(addr - range->start) >> PAGE_SHIFT];
	hmm_vma_walk->ptelocked = false;
	hmm_vma_walk->pmdlocked = false;

	if (minfo) {
		hmm_vma_walk->ptl = pmd_lock(mm, pmdp);
		hmm_vma_walk->pmdlocked = true;
		pmd = pmdp_get(pmdp);
	} else
		pmd = pmdp_get_lockless(pmdp);

	if (pmd_none(pmd)) {
		r = hmm_vma_walk_hole(start, end, -1, walk);

		if (hmm_vma_walk->pmdlocked) {
			spin_unlock(hmm_vma_walk->ptl);
			hmm_vma_walk->pmdlocked = false;
		}
		return r;
	}

	if (thp_migration_supported() && pmd_is_migration_entry(pmd)) {
		unsigned int required_fault =
			hmm_range_need_fault(hmm_vma_walk, hmm_pfns_start, npages, 0);
		/*
		 * Our own migration entry, collected earlier in this walk.
		 * Decided while the pmd lock (taken when migrating) still holds.
		 */
		bool own = minfo && hmm_pfn_collected(hmm_pfns_start[0]) &&
			   hmm_pfn_to_page(hmm_pfns_start[0]) ==
			   softleaf_to_page(softleaf_from_pmd(pmd));

		if (hmm_vma_walk->pmdlocked) {
			spin_unlock(hmm_vma_walk->ptl);
			hmm_vma_walk->pmdlocked = false;
		}

		if (own)
			return 0;

		/* Not ours: entries collected from a vanished page table are gone */
		hmm_vma_handle_migrate_prepare_rollback(hmm_vma_walk, start, end,
							hmm_pfns_start);

		/* Someone else's migration: when migrating, don't wait (see pte level) */
		if (required_fault && !minfo) {
			hmm_vma_walk->last = addr;
			pmd_migration_entry_wait(walk->mm, pmdp);
			return -EBUSY;
		}
		for (i = 0; start < end; start += PAGE_SIZE, i++)
			hmm_pfns_start[i] &= HMM_PFN_INOUT_FLAGS;

		return 0;
	}

	if (pmd_trans_huge(pmd) || !pmd_present(pmd)) {
		if (!pmd_present(pmd)) {
			r = hmm_vma_handle_absent_pmd(walk, start, end, hmm_pfns_start,
						      pmd);
			/* If not migrating we are done */
			if (r || !minfo) {
				if (hmm_vma_walk->pmdlocked) {
					spin_unlock(hmm_vma_walk->ptl);
					hmm_vma_walk->pmdlocked = false;
				}
				return r;
			}
		}

		if (pmd_trans_huge(pmd)) {
			/*
			 * No need to take pmd_lock here if not migrating,
			 * even if some other thread is splitting the huge
			 * pmd we will get that event through mmu_notifier callback.
			 *
			 * So just read pmd value and check again it's a transparent
			 * huge or device mapping one and compute corresponding pfn
			 * values.
			 */

			if (!minfo) {
				pmd = pmdp_get_lockless(pmdp);
				if (!pmd_trans_huge(pmd))
					goto again;
			}

			r = hmm_vma_handle_pmd(walk, start, end, hmm_pfns_start, pmd);

			/* If not migrating we are done */
			if (r || !minfo) {
				if (hmm_vma_walk->pmdlocked) {
					spin_unlock(hmm_vma_walk->ptl);
					hmm_vma_walk->pmdlocked = false;
				}
				return r;
			}
		}

		r = hmm_vma_handle_migrate_prepare_pmd(walk, pmdp, start, end, hmm_pfns_start);

		if (hmm_vma_walk->pmdlocked) {
			spin_unlock(hmm_vma_walk->ptl);
			hmm_vma_walk->pmdlocked = false;
		}

		/*
		 * hmm_vma_handle_migrate_prepare_pmd() splits the huge pmd in
		 * place when needed and returns -EBUSY to walk the range again
		 * as PTEs. Without a notifier that happens in the retry loop of
		 * hmm_range_fault_locked(). With a notifier, the split's
		 * MMU_NOTIFY_CLEAR invalidation ends the walk with -EBUSY: the
		 * caller aborts and retries the range under its own retry policy
		 * (timeout), at the cost of one extra pass per huge pmd split.
		 * That is every collected THP not migrated whole with
		 * MIGRATE_VMA_SELECT_COMPOUND.
		 */
		return r;
	}

	if (hmm_vma_walk->pmdlocked) {
		spin_unlock(hmm_vma_walk->ptl);
		hmm_vma_walk->pmdlocked = false;
	}

	/*
	 * We have handled all the valid cases above ie either none, migration,
	 * huge or transparent huge. At this point either it is a valid pmd
	 * entry pointing to pte directory or it is a bad pmd that will not
	 * recover.
	 */
	if (pmd_bad(pmd)) {
		if (hmm_range_need_fault(hmm_vma_walk, hmm_pfns_start, npages, 0))
			return -EFAULT;
		return hmm_pfns_fill(start, end, hmm_vma_walk, HMM_PFN_ERROR);
	}

	if (minfo) {
		ptep = pte_offset_map_lock(mm, pmdp, addr, &hmm_vma_walk->ptl);
		if (ptep) {
			lazy_mmu_mode_enable();
			hmm_vma_walk->ptelocked = true;
		}
	} else {
		ptep = pte_offset_map(pmdp, addr);
	}
	/* The pte table is gone: re-read the pmd and continue at addr */
	if (!ptep)
		goto again;

	for (; addr < end; addr += PAGE_SIZE, ptep++, hmm_pfns++) {

		r = hmm_vma_handle_pte(walk, addr, end, pmdp, ptep, hmm_pfns);
		if (r) {
			/* hmm_vma_handle_pte() did pte_unmap() / pte_unmap_unlock */
			if (unmapped)
				flush_tlb_range(walk->vma, start, addr);
			return r;
		}

		r = hmm_vma_handle_migrate_prepare(walk, pmdp, ptep, addr, hmm_pfns, &unmapped);
		if (r == HMM_MIGRATE_REWALK) {
			HMM_ASSERT_UNLOCKED(hmm_vma_walk);
			if (unmapped) {
				flush_tlb_range(walk->vma, start, addr);
				unmapped = false;
			}
			/*
			 * The pte lock was dropped and the pmd may have changed:
			 * re-read it and continue at addr, as migrate_vma_setup()
			 * has always done. A changed pmd is handled for the whole
			 * range. Entries collected before addr are not revisited:
			 * if their migration ptes are gone meanwhile, finalize
			 * releases them (see
			 * hmm_vma_handle_migrate_prepare_rollback()).
			 */
			goto again;
		}
		if (r == HMM_MIGRATE_SKIP) {
			/*
			 * Locking or splitting the folio failed, and the split
			 * helper already dropped the PTE lock. addr keeps its
			 * valid pfn. The rest of the pmd range is not walked
			 * further, as migrate_vma_setup() has always done:
			 * entries there keep what an earlier pass wrote, and
			 * entries already collected stay collected. When
			 * migrating, collection and faulting are best effort
			 * (see hmm_range_fault()).
			 */
			HMM_ASSERT_UNLOCKED(hmm_vma_walk);
			if (unmapped)
				flush_tlb_range(walk->vma, start, addr);
			return 0;
		}
	}

	if (unmapped)
		flush_tlb_range(walk->vma, start, addr);

	if (hmm_vma_walk->ptelocked) {
		lazy_mmu_mode_disable();
		pte_unmap_unlock(ptep - 1, hmm_vma_walk->ptl);
		hmm_vma_walk->ptelocked = false;
	} else {
		pte_unmap(ptep - 1);
	}

	return 0;
}

#if defined(CONFIG_HAVE_ARCH_TRANSPARENT_HUGEPAGE_PUD)
static inline unsigned long pud_to_hmm_pfn_flags(struct hmm_range *range,
						 pud_t pud)
{
	if (!pud_present(pud))
		return 0;
	return (pud_write(pud) ? (HMM_PFN_VALID | HMM_PFN_WRITE) :
				 HMM_PFN_VALID) |
	       hmm_pfn_flags_order(PUD_SHIFT - PAGE_SHIFT);
}

static int hmm_vma_walk_pud(pud_t *pudp, unsigned long start, unsigned long end,
		struct mm_walk *walk)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	unsigned long addr = start;
	pud_t pud;
	spinlock_t *ptl = pud_trans_huge_lock(pudp, walk->vma);

	if (!ptl)
		return 0;

	/* Normally we don't want to split the huge page */
	walk->action = ACTION_CONTINUE;

	pud = pudp_get(pudp);
	if (!pud_present(pud)) {
		spin_unlock(ptl);
		return hmm_vma_walk_hole(start, end, -1, walk);
	}

	if (pud_leaf(pud)) {
		unsigned long i, npages, pfn;
		unsigned int required_fault;
		unsigned long *hmm_pfns;
		unsigned long cpu_flags;

		i = (addr - range->start) >> PAGE_SHIFT;
		npages = (end - addr) >> PAGE_SHIFT;
		hmm_pfns = &range->hmm_pfns[i];

		cpu_flags = pud_to_hmm_pfn_flags(range, pud);
		required_fault = hmm_range_need_fault(hmm_vma_walk, hmm_pfns,
						      npages, cpu_flags);
		if (required_fault) {
			spin_unlock(ptl);
			return hmm_record_fault(addr, end, required_fault, walk);
		}

		pfn = pud_pfn(pud) + ((addr & ~PUD_MASK) >> PAGE_SHIFT);
		for (i = 0; i < npages; ++i, ++pfn) {
			hmm_pfns[i] &= HMM_PFN_INOUT_FLAGS;
			hmm_pfns[i] |= pfn | cpu_flags;
		}
		goto out_unlock;
	}

	/* Ask for the PUD to be split */
	walk->action = ACTION_SUBTREE;

out_unlock:
	spin_unlock(ptl);
	return 0;
}
#else
#define hmm_vma_walk_pud	NULL
#endif

#ifdef CONFIG_HUGETLB_PAGE
static int hmm_vma_walk_hugetlb_entry(pte_t *pte, unsigned long hmask,
				      unsigned long start, unsigned long end,
				      struct mm_walk *walk)
{
	unsigned long addr = start, i, pfn;
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	struct vm_area_struct *vma = walk->vma;
	unsigned int required_fault;
	unsigned long pfn_req_flags;
	unsigned long cpu_flags;
	spinlock_t *ptl;
	pte_t entry;

	ptl = huge_pte_lock(hstate_vma(vma), walk->mm, pte);
	entry = huge_ptep_get(walk->mm, addr, pte);

	i = (start - range->start) >> PAGE_SHIFT;
	pfn_req_flags = range->hmm_pfns[i];
	cpu_flags = pte_to_hmm_pfn_flags(range, entry) |
		    hmm_pfn_flags_order(huge_page_order(hstate_vma(vma)));
	required_fault =
		hmm_pte_need_fault(hmm_vma_walk, pfn_req_flags, cpu_flags);
	if (required_fault) {
		spin_unlock(ptl);
		return hmm_record_fault(addr, end, required_fault, walk);
	}

	pfn = pte_pfn(entry) + ((start & ~hmask) >> PAGE_SHIFT);
	for (; addr < end; addr += PAGE_SIZE, i++, pfn++) {
		range->hmm_pfns[i] &= HMM_PFN_INOUT_FLAGS;
		range->hmm_pfns[i] |= pfn | cpu_flags;
	}

	spin_unlock(ptl);
	return 0;
}
#else
#define hmm_vma_walk_hugetlb_entry NULL
#endif /* CONFIG_HUGETLB_PAGE */

static int hmm_vma_walk_test(unsigned long start, unsigned long end,
			     struct mm_walk *walk)
{
	struct hmm_vma_walk *hmm_vma_walk = walk->private;
	struct hmm_range *range = hmm_vma_walk->range;
	struct vm_area_struct *vma = walk->vma;
	/* Migration without faulting moves pages regardless of VM_READ */
	bool migrate_only = hmm_select_migrate(range) &&
			    !(range->default_flags & HMM_PFN_REQ_FAULT);

	if (!(vma->vm_flags & (VM_IO | VM_PFNMAP)) &&
	    (vma->vm_flags & VM_READ || migrate_only))
		return hmm_vma_capture_migrate_range(start, end, walk);

	/*
	 * vma ranges that don't have struct page backing them or map I/O
	 * devices directly cannot be handled by hmm_range_fault().
	 *
	 * If the vma does not allow read access, then assume that it does not
	 * allow write access either. HMM does not support architectures that
	 * allow write without read.
	 *
	 * If a fault or migration is requested for an unsupported range then
	 * it is a hard failure.
	 */
	if (hmm_select_migrate(range) ||
	    hmm_range_need_fault(hmm_vma_walk,
				 range->hmm_pfns +
					 ((start - range->start) >> PAGE_SHIFT),
				 (end - start) >> PAGE_SHIFT, 0))
		return -EFAULT;

	hmm_pfns_fill(start, end, hmm_vma_walk, HMM_PFN_ERROR);

	/* Skip this vma and continue processing the next vma. */
	return 1;
}

static const struct mm_walk_ops hmm_walk_ops = {
	.pud_entry	= hmm_vma_walk_pud,
	.pmd_entry	= hmm_vma_walk_pmd,
	.pte_hole	= hmm_vma_walk_hole,
	.hugetlb_entry	= hmm_vma_walk_hugetlb_entry,
	.test_walk	= hmm_vma_walk_test,
	.walk_lock	= PGWALK_RDLOCK,
};

/*
 * hmm_do_fault - fault in a range recorded by a walk callback
 *
 * Called from the outer loop in hmm_range_fault_locked() after a callback
 * returned HMM_FAULT_PENDING.  At this point we hold only mmap_lock;
 * the page-table spinlock and any hugetlb_vma_lock acquired by the walk
 * framework have already been released by the unwind.
 *
 * Returns -EBUSY on success (all pages faulted, caller should re-walk).
 * Returns a negative errno on failure.
 */
static int hmm_do_fault(struct mm_struct *mm,
			struct hmm_vma_walk *hmm_vma_walk)
{
	unsigned long addr = hmm_vma_walk->last;
	unsigned long end = hmm_vma_walk->fault_end;
	unsigned int required_fault = hmm_vma_walk->required_fault;
	unsigned int fault_flags = FAULT_FLAG_REMOTE;
	struct vm_area_struct *vma;

	if (hmm_vma_walk->mmlocked)
		fault_flags |= FAULT_FLAG_ALLOW_RETRY | FAULT_FLAG_KILLABLE;

	vma = vma_lookup(mm, addr);
	if (!vma)
		return -EFAULT;

	if (required_fault & HMM_NEED_WRITE_FAULT) {
		if (!(vma->vm_flags & VM_WRITE))
			return -EPERM;
		fault_flags |= FAULT_FLAG_WRITE;
	}

	for (; addr < end; addr += PAGE_SIZE) {
		vm_fault_t ret;

		ret = handle_mm_fault(vma, addr, fault_flags, NULL);

		if (ret & (VM_FAULT_COMPLETED | VM_FAULT_RETRY)) {
			if (hmm_vma_walk->mmlocked)    /* needed by sparse */
				*hmm_vma_walk->mmlocked = false;
			else
				WARN_ON_ONCE(1);    /* broken fault handler */
			return HMM_FAULT_UNLOCKED;
		}

		if (ret & VM_FAULT_ERROR) {
			int err = vm_fault_to_errno(ret, 0);

			if (WARN_ON(!err))
				err = -EINVAL;

			return err;
		}
	}

	return -EBUSY;
}

static int hmm_range_fault_locked(struct hmm_range *range, bool *locked)
{
	struct hmm_vma_walk hmm_vma_walk = {
		.range = range,
		.mmlocked = locked,
		.last = range->start,
	};
	/*
	 *  Could be serving a device fault or come from migrate
	 *  entry point. For the former we have not resolved the vma
	 *  yet, and the latter we don't have a notifier (but have a vma).
	 *
	 */
	struct mm_struct *mm;
	int ret;

	/* Checked once here, so the migration helpers can rely on it */
	if ((range->default_flags & HMM_PFN_REQ_MIGRATE) &&
	    WARN_ON_ONCE(!range->migrate))
		return -EINVAL;
	mm = hmm_range_fault_mm(range);

	/* Migration is incompatible with mmap lock drop */
	if (locked && hmm_select_migrate(range))
		return -EINVAL;

	/*
	 * Migration takes its requests only from default_flags, so the input
	 * pfns carry nothing. Clear them so that collected entries can be
	 * told apart reliably during the walk and on rollback.
	 * A migrating call doesn't resume a previous one: the caller must
	 * finish the previous attempt with migrate_vma_pages() and
	 * migrate_vma_finalize() before calling again.
	 */
	if (hmm_select_migrate(range)) {
		WARN_ON_ONCE(range->pfn_flags_mask);
		WARN_ON_ONCE(range->dev_private_owner !=
			     hmm_migrate_pgmap_owner(range));
		memset(range->hmm_pfns, 0,
		       ((range->end - range->start) >> PAGE_SHIFT) *
		       sizeof(*range->hmm_pfns));
	}

	mmap_assert_locked(mm);

	do {
		/* If range is no longer valid force retry. */
		if (range->notifier && mmu_interval_check_retry(range->notifier,
								range->notifier_seq)) {
			ret =  -EBUSY;
			break;
		}
		ret = walk_page_range(mm, hmm_vma_walk.last, range->end,
				      &hmm_walk_ops, &hmm_vma_walk);
		/*
		 * When HMM_FAULT_PENDING is returned a walk callback
		 * recorded a range that needs handle_mm_fault();
		 * hmm_do_fault() runs the fault outside walk_page_range()
		 * (so no page-table or hugetlb_vma_lock is held) and
		 * returns -EBUSY so the loop re-walks and picks up the
		 * now-present entries.
		 */
		if (ret == HMM_FAULT_PENDING) {
			/*
			 * Don't hold the migrate invalidation across a
			 * possibly sleeping fault. Already collected entries
			 * stay locked and referenced, and the next walk
			 * reopens the invalidation. Entries below last are not
			 * revisited; if their migration ptes vanish meanwhile,
			 * the caller's migrate_vma_finalize() still releases
			 * them, as after migrate_vma_setup(). Whatever removed
			 * them also invalidated the range, so the caller's
			 * mmu_interval_read_retry() keeps it from mapping the
			 * unused destination on the device.
			 */
			hmm_vma_migrate_disarm(&hmm_vma_walk);
			ret = hmm_do_fault(mm, &hmm_vma_walk);
			if (ret == HMM_FAULT_UNLOCKED) {
				ret = fatal_signal_pending(current) ? -EINTR :
					-EBUSY;
				break;
			}
			/*
			 * A fault can return without making the entry present
			 * (e.g. a migrate_to_ram() that didn't migrate), so the
			 * next walk faults it again. A migrating walk keeps
			 * collected folios locked across these re-walks, and
			 * migrate_vma_setup() has no notifier to end them: let
			 * a fatal signal end it.
			 */
			if (ret == -EBUSY && hmm_select_migrate(range) &&
			    fatal_signal_pending(current)) {
				ret = -EINTR;
				break;
			}
		}
		/*
		 * When -EBUSY is returned the loop restarts with
		 * hmm_vma_walk.last set to an address that has not been stored
		 * in pfns. All entries < last in the pfn array are set to their
		 * output, and all >= are still at their input values.
		 */
	} while (ret == -EBUSY);

	hmm_vma_post_range_fault(&hmm_vma_walk);
	return ret;
}

/**
 * hmm_range_fault - try to fault some address in a virtual address range
 * @range:	argument structure
 *
 * Returns 0 on success or one of the following error codes:
 *
 * -EINVAL:	Invalid arguments or mm or virtual address is in an invalid vma
 *		(e.g., device file vma).
 * -ENOMEM:	Out of memory.
 * -EPERM:	Invalid permission (e.g., asking for write and range is read
 *		only).
 * -EBUSY:	The range has been invalidated and the caller needs to wait for
 *		the invalidation to finish.
 * -EFAULT:     A page was requested to be valid and could not be made valid
 *              ie it has no backing VMA or it is illegal to access
 * -ERANGE:     When migrating, the range is not covered by a single VMA
 *              (a range starting in a hole gets -EFAULT instead).
 * -EINTR:      When migrating, a fatal signal is pending after a fault.
 *
 * When migrating (HMM_PFN_REQ_MIGRATE), collection and faulting are best
 * effort: the call can succeed with entries left without HMM_PFN_VALID, even
 * with HMM_PFN_REQ_FAULT, so callers check each entry.
 *
 * This is similar to get_user_pages(), except that it can read the page tables
 * without mutating them (ie causing faults).
 *
 * The mmap lock must be held by the caller and will remain held on return.
 * New users should prefer hmm_range_fault_unlocked_timeout() unless they
 * specifically need to keep the mmap lock held across the call like while
 * migrating. This helper cannot support VMAs whose fault handlers need to
 * drop the mmap lock.
 *
 * If want to do migration after faulting, call hmm_range_fault() with
 * range.default_flags of HMM_PFN_REQ_MIGRATE, and optionally
 * HMM_PFN_REQ_FAULT|HMM_PFN_REQ_WRITE, and initialize range->migrate field.
 * range->migrate->vma will be populated during the call,
 * and must be stable across the whole migrate process, which is
 * why mmap_lock must be held around this call.
 *
 * When HMM_PFN_REQ_MIGRATE is set, migration collection may be partial on
 * return and the caller takes responsibility for completing or aborting it.
 * Collection is then best effort: a folio that can't be locked is left as
 * reported, and if a large folio can't be locked for splitting or can't be
 * split, the rest of its pmd range is not walked further (not faulted or
 * collected), even with HMM_PFN_REQ_FAULT. Entries under another migration
 * are not waited for, as that could deadlock: they are reported as 0 (not
 * valid) and not collected. When faulting, a folio shared with other
 * processes (after fork, or KSM) is not collected but left as reported (see
 * hmm_migrate_collectable()); a write fault gives this process its own copy
 * first. Callers check HMM_PFN_VALID and HMM_PFN_MIGRATE per entry.
 *
 * Other tasks' faults on collected pages wait until the migration is
 * finalized, so the caller must not hold locks across the call that it
 * takes again before migrate_vma_finalize().
 *
 * On success, the caller calls migrate_hmm_range_setup() and then either
 * completes the migration (prepare destination pages, migrate_vma_pages(),
 * update device mappings as needed, migrate_vma_finalize()) or aborts it as
 * below. Either way migrate_vma_finalize() must be called.
 *
 * On any error, including -EBUSY, the caller must call
 * migrate_hmm_range_setup(), migrate_vma_pages() with no valid destination
 * entries, and migrate_vma_finalize() to abort the partial migration before
 * retrying. A migrating call clears range->hmm_pfns on entry and does not
 * resume a previous attempt.
 *
 * The mmap read lock must remain held until the migration has either been
 * completed or aborted.
 */
int hmm_range_fault(struct hmm_range *range)
{
	return hmm_range_fault_locked(range, NULL);
}
EXPORT_SYMBOL(hmm_range_fault);

/**
 * hmm_range_fault_unlocked_timeout - fault in a range with a retry timeout
 * @range:	argument structure
 * @timeout:	timeout in jiffies for internal -EBUSY retries, or 0 to retry
 *		indefinitely
 *
 * The caller must not hold the mmap lock. The function takes the mmap read
 * lock internally and allows handle_mm_fault() to drop it during faults. If
 * the mmap lock is dropped or the range is invalidated, the function refreshes
 * range->notifier_seq and restarts the walk internally.
 *
 * Passing 0 for @timeout retries indefinitely. A non-zero @timeout is a caller
 * policy limit for repeated mmu-notifier invalidation retries. HMM does not
 * interrupt page fault handling when the timeout expires, but returns -EBUSY
 * if the retry budget is exhausted before a stable range is obtained.
 *
 * Returns 0 on success or one of the error codes documented for
 * hmm_range_fault(). -EINTR is returned if mmap_lock acquisition is
 * interrupted or a fatal signal is pending during retry handling.
 */
int hmm_range_fault_unlocked_timeout(struct hmm_range *range,
				     unsigned long timeout)
{
	struct mm_struct *mm = range->notifier->mm;
	unsigned long deadline = 0;
	bool locked = false;
	int ret;

	do {
		/*
		 * If the previous fault dropped mmap_lock, then the fault
		 * handler made progress. Restart the retry timeout in that
		 * case, but keep the existing deadline for ordinary -EBUSY
		 * retries.
		 */
		if (timeout && !locked)
			deadline = jiffies + timeout;

		range->notifier_seq =
			mmu_interval_read_begin(range->notifier);

		ret = mmap_read_lock_killable(mm);
		if (ret)
			return ret;

		if (check_stable_address_space(mm)) {
			mmap_read_unlock(mm);
			return -EFAULT;
		}

		if (timeout && time_after(jiffies, deadline)) {
			mmap_read_unlock(mm);
			return -EBUSY;
		}

		locked = true;
		ret = hmm_range_fault_locked(range, &locked);
		if (locked)
			mmap_read_unlock(mm);
	} while (ret == -EBUSY);

	return ret;
}
EXPORT_SYMBOL(hmm_range_fault_unlocked_timeout);

/**
 * hmm_dma_map_alloc - Allocate HMM map structure
 * @dev: device to allocate structure for
 * @map: HMM map to allocate
 * @nr_entries: number of entries in the map
 * @dma_entry_size: size of the DMA entry in the map
 *
 * Allocate the HMM map structure and all the lists it contains.
 * Return 0 on success, -ENOMEM on failure.
 */
int hmm_dma_map_alloc(struct device *dev, struct hmm_dma_map *map,
		      size_t nr_entries, size_t dma_entry_size)
{
	bool dma_need_sync = false;
	bool use_iova;

	WARN_ON_ONCE(!(nr_entries * PAGE_SIZE / dma_entry_size));

	/*
	 * The HMM API violates our normal DMA buffer ownership rules and can't
	 * transfer buffer ownership.  The dma_addressing_limited() check is a
	 * best approximation to ensure no swiotlb buffering happens.
	 */
#ifdef CONFIG_DMA_NEED_SYNC
	dma_need_sync = !dev_dma_skip_sync(dev);
#endif /* CONFIG_DMA_NEED_SYNC */
	if (dma_need_sync || dma_addressing_limited(dev))
		return -EOPNOTSUPP;

	map->dma_entry_size = dma_entry_size;
	map->pfn_list = kvzalloc_objs(*map->pfn_list, nr_entries,
				      GFP_KERNEL | __GFP_NOWARN);
	if (!map->pfn_list)
		return -ENOMEM;

	use_iova = dma_iova_try_alloc(dev, &map->state, 0,
			nr_entries * PAGE_SIZE);
	if (!use_iova && dma_need_unmap(dev)) {
		map->dma_list = kvzalloc_objs(*map->dma_list, nr_entries,
					      GFP_KERNEL | __GFP_NOWARN);
		if (!map->dma_list)
			goto err_dma;
	}
	return 0;

err_dma:
	kvfree(map->pfn_list);
	return -ENOMEM;
}
EXPORT_SYMBOL_GPL(hmm_dma_map_alloc);

/**
 * hmm_dma_map_free - iFree HMM map structure
 * @dev: device to free structure from
 * @map: HMM map containing the various lists and state
 *
 * Free the HMM map structure and all the lists it contains.
 */
void hmm_dma_map_free(struct device *dev, struct hmm_dma_map *map)
{
	if (dma_use_iova(&map->state))
		dma_iova_free(dev, &map->state);
	kvfree(map->pfn_list);
	kvfree(map->dma_list);
}
EXPORT_SYMBOL_GPL(hmm_dma_map_free);

/**
 * hmm_dma_map_pfn - Map a physical HMM page to DMA address
 * @dev: Device to map the page for
 * @map: HMM map
 * @idx: Index into the PFN and dma address arrays
 * @p2pdma_state: PCI P2P state.
 *
 * dma_alloc_iova() allocates IOVA based on the size specified by their use in
 * iova->size. Call this function after IOVA allocation to link whole @page
 * to get the DMA address. Note that very first call to this function
 * will have @offset set to 0 in the IOVA space allocated from
 * dma_alloc_iova(). For subsequent calls to this function on same @iova,
 * @offset needs to be advanced by the caller with the size of previous
 * page that was linked + DMA address returned for the previous page that was
 * linked by this function.
 */
dma_addr_t hmm_dma_map_pfn(struct device *dev, struct hmm_dma_map *map,
			   size_t idx,
			   struct pci_p2pdma_map_state *p2pdma_state)
{
	struct dma_iova_state *state = &map->state;
	dma_addr_t *dma_addrs = map->dma_list;
	unsigned long *pfns = map->pfn_list;
	struct page *page = hmm_pfn_to_page(pfns[idx]);
	phys_addr_t paddr = hmm_pfn_to_phys(pfns[idx]);
	size_t offset = idx * map->dma_entry_size;
	unsigned long attrs = DMA_ATTR_REQUIRE_COHERENT;
	dma_addr_t dma_addr;
	int ret;

	if ((pfns[idx] & HMM_PFN_DMA_MAPPED) &&
	    !(pfns[idx] & HMM_PFN_P2PDMA_BUS)) {
		/*
		 * We are in this flow when there is a need to resync flags,
		 * for example when page was already linked in prefetch call
		 * with READ flag and now we need to add WRITE flag
		 *
		 * This page was already programmed to HW and we don't want/need
		 * to unlink and link it again just to resync flags.
		 */
		if (dma_use_iova(state))
			return state->addr + offset;

		/*
		 * Without dma_need_unmap, the dma_addrs array is NULL, thus we
		 * need to regenerate the address below even if there already
		 * was a mapping. But !dma_need_unmap implies that the
		 * mapping stateless, so this is fine.
		 */
		if (dma_need_unmap(dev))
			return dma_addrs[idx];

		/* Continue to remapping */
	}

	switch (pci_p2pdma_state(p2pdma_state, dev, page)) {
	case PCI_P2PDMA_MAP_NONE:
		break;
	case PCI_P2PDMA_MAP_THRU_HOST_BRIDGE:
		attrs |= DMA_ATTR_MMIO;
		pfns[idx] |= HMM_PFN_P2PDMA;
		break;
	case PCI_P2PDMA_MAP_BUS_ADDR:
		pfns[idx] |= HMM_PFN_P2PDMA_BUS | HMM_PFN_DMA_MAPPED;
		return pci_p2pdma_bus_addr_map(p2pdma_state->mem, paddr);
	default:
		return DMA_MAPPING_ERROR;
	}

	if (dma_use_iova(state)) {
		ret = dma_iova_link(dev, state, paddr, offset,
				    map->dma_entry_size, DMA_BIDIRECTIONAL,
				    attrs);
		if (ret)
			goto error;

		ret = dma_iova_sync(dev, state, offset, map->dma_entry_size);
		if (ret) {
			dma_iova_unlink(dev, state, offset, map->dma_entry_size,
					DMA_BIDIRECTIONAL, attrs);
			goto error;
		}

		dma_addr = state->addr + offset;
	} else {
		if (WARN_ON_ONCE(dma_need_unmap(dev) && !dma_addrs))
			goto error;

		dma_addr = dma_map_phys(dev, paddr, map->dma_entry_size,
					DMA_BIDIRECTIONAL, attrs);
		if (dma_mapping_error(dev, dma_addr))
			goto error;

		if (dma_need_unmap(dev))
			dma_addrs[idx] = dma_addr;
	}
	pfns[idx] |= HMM_PFN_DMA_MAPPED;
	return dma_addr;
error:
	pfns[idx] &= ~HMM_PFN_P2PDMA;
	return DMA_MAPPING_ERROR;

}
EXPORT_SYMBOL_GPL(hmm_dma_map_pfn);

/**
 * hmm_dma_unmap_pfn - Unmap a physical HMM page from DMA address
 * @dev: Device to unmap the page from
 * @map: HMM map
 * @idx: Index of the PFN to unmap
 *
 * Returns true if the PFN was mapped and has been unmapped, false otherwise.
 */
bool hmm_dma_unmap_pfn(struct device *dev, struct hmm_dma_map *map, size_t idx)
{
	const unsigned long valid_dma = HMM_PFN_VALID | HMM_PFN_DMA_MAPPED;
	struct dma_iova_state *state = &map->state;
	dma_addr_t *dma_addrs = map->dma_list;
	unsigned long *pfns = map->pfn_list;
	unsigned long attrs = DMA_ATTR_REQUIRE_COHERENT;

	if ((pfns[idx] & valid_dma) != valid_dma)
		return false;

	if (pfns[idx] & HMM_PFN_P2PDMA)
		attrs |= DMA_ATTR_MMIO;

	if (pfns[idx] & HMM_PFN_P2PDMA_BUS)
		; /* no need to unmap bus address P2P mappings */
	else if (dma_use_iova(state))
		dma_iova_unlink(dev, state, idx * map->dma_entry_size,
				map->dma_entry_size, DMA_BIDIRECTIONAL, attrs);
	else if (dma_need_unmap(dev))
		dma_unmap_phys(dev, dma_addrs[idx], map->dma_entry_size,
			       DMA_BIDIRECTIONAL, attrs);

	pfns[idx] &=
		~(HMM_PFN_DMA_MAPPED | HMM_PFN_P2PDMA | HMM_PFN_P2PDMA_BUS);
	return true;
}
EXPORT_SYMBOL_GPL(hmm_dma_unmap_pfn);
