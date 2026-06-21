#ifndef CACHE_H
#define CACHE_H

#include "cache_base.h"
#include "cache_set.h"
#include "cache_block_info.h"
#include "utils.h"
#include "hash_map_set.h"
#include "cache_perf_model.h"
#include "shmem_perf_model.h"
#include "lock.h"
#include "log.h"
#include "core.h"
#include "fault_injection.h"

#include <unordered_map>
#include <list>
#include <vector>

// Define to enable the set usage histogram
//#define ENABLE_SET_USAGE_HIST

// Management tiers for software-declared "managed" data, in INCREASING residency
// priority (a higher tier is evicted only after all lower tiers are exhausted):
//   WEIGHT (T2): streamed, single-use per token -> evict-after-use (first to go).
//   KV     (T1): reused every token -> protected; evicted only under capacity deficit.
//   ACT    (T0): tiny, op-scoped -> never auto-evicted.
enum SpmClass { SPM_WEIGHT = 0, SPM_KV = 1, SPM_ACT = 2, SPM_NCLASS = 3 };

// Global table of software-declared "managed" address ranges that the LLC-SPM owns.
// The runtime registers tensor [base,size) ranges with a class (weight / KV / activation)
// via a magic instruction; the LLC routes managed addresses to the scratchpad (and tiers
// their residency by class) and bypasses unmanaged addresses (stack, scalars, ...)
// straight to DRAM. Append-only, populated before the region of interest; reads dominate.
class SpmRegions
{
   public:
      static const int NLEVEL = 28;                       // index by MemComponent::component_t
      static SpmRegions& get();
      void addRange(IntPtr base, UInt64 size, int klass);
      int  classOf(IntPtr addr) const;                    // SPM_* class, or -1 if unmanaged
      bool contains(IntPtr addr) const { return classOf(addr) >= 0; }
      bool profilingEnabled() const;                      // SPM_PROFILE env: per-(level,class) counts
      void recordAccess(int component, int klass, bool hit);
      void recordTiming(int klass, bool timely);          // LLC-SPM hit that was timely vs late (in-flight)
      void recordSpmMiss(int klass);                       // LLC-SPM demand miss (not resident)
      void recordWbDrop() { m_wb_dropped++; }             // a DRAM writeback skipped (no-writeback)
      void printSummary() const;
      ~SpmRegions();
   private:
      struct Range { IntPtr base, end; int klass; };
      mutable Lock m_lock;
      std::vector<Range> m_ranges;                        // kept sorted by base; lock-free reads during ROI
      UInt64 m_bytes[SPM_NCLASS] = {0, 0, 0};
      // Per cache level (MemComponent) x class demand hit/miss (non-atomic; approximate ratios).
      UInt64 m_hit[NLEVEL][SPM_NCLASS] = {};
      UInt64 m_miss[NLEVEL][SPM_NCLASS] = {};
      // LLC-SPM hit timeliness: resident-and-complete (timely) vs resident-but-in-flight (late).
      UInt64 m_timely[SPM_NCLASS] = {};
      UInt64 m_late[SPM_NCLASS] = {};
      UInt64 m_spm_miss[SPM_NCLASS] = {};
      UInt64 m_wb_dropped = 0;        // DRAM writebacks avoided by no-writeback
};

class Cache : public CacheBase
{
   private:
      bool m_enabled;

      // Cache counters
      UInt64 m_num_accesses;
      UInt64 m_num_hits;

      // Generic Cache Info
      cache_t m_cache_type;
      CacheSet** m_sets;
      CacheSetInfo* m_set_info;

      FaultInjector *m_fault_injector;

      // Scratchpad (SPM) mode: when enabled (perf_model/<cfg>/scratchpad=true) the
      // cache is reconfigured as a flat, fully-associative SRAM. The notion of
      // sets/ways disappears: any line may reside anywhere, so there are no conflict
      // misses (capacity-only) and no tag-array lookup. Residency is tracked by a
      // single hash map; m_sets/m_set_info are not allocated in this mode.
      //
      // m_spm_sw_managed (default true) makes it a genuine *software-managed* SPM with a
      // DATAFLOW-DIRECTED, CLASS-TIERED residency policy:
      //   - demand misses to UNMANAGED data bypass to DRAM (handled in CacheCntlr);
      //   - managed data is held in the SPM and evicted by tier (SpmClass): a fill that
      //     overflows the SPM evicts the oldest WEIGHT (T2, evict-after-use ring) first,
      //     then the oldest KV (T1, only under deficit -- a recency window), never an
      //     activation (T0). This is Belady on the static schedule: weights' next use is
      //     a whole token away (farthest), KV's is the next token (near).
      // m_spm_sw_managed=false falls back to a plain flat fully-associative cache
      // (global LRU over all lines, no classes) -- the hardware-cache ablation baseline.
      bool m_scratchpad;
      bool m_spm_sw_managed;
      bool m_spm_no_writeback;      // drop read-only(weight)/on-chip-only(act) evicts w/o DRAM writeback
      UInt64 m_spm_capacity;        // total lines the SRAM can hold

      struct SpmLine { CacheBlockInfo* info; int klass; bool queued; std::list<IntPtr>::iterator it; };
      std::unordered_map<IntPtr, SpmLine> m_spm_lines;   // tag -> line
      std::list<IntPtr> m_spm_lru;                        // !sw_managed: global LRU (front=MRU)
      std::list<IntPtr> m_spm_wq;                         // sw_managed T2: weights, FIFO (front=oldest=victim)
      std::list<IntPtr> m_spm_kvq;                        // sw_managed T1: KV, FIFO=token order (front=oldest)
      Lock m_spm_lock;                                    // serializes flat-map mutations across cores

      // CacheBlockInfo objects are NEVER freed during the run: like the set-based cache
      // (which reuses block-info slots in place), we recycle them through a free list so
      // that pointers held elsewhere by the coherence protocol stay valid (a stale read
      // returns INVALID, never freed garbage). m_spm_pool owns every object for cleanup.
      std::vector<CacheBlockInfo*> m_spm_pool;
      std::vector<CacheBlockInfo*> m_spm_free;

      CacheBlockInfo* spmAllocBlock(IntPtr tag);                   // get a clean block (caller holds m_spm_lock)
      void spmTouch(IntPtr tag);                                   // LRU promote (!sw_managed; caller holds lock)
      std::list<IntPtr>& spmListFor(int klass);                    // eviction list for a line (caller holds lock)
      void spmEvictVictim(IntPtr victim_tag, bool* eviction, IntPtr* evict_addr,
                          CacheBlockInfo* evict_block_info);       // report+recycle a victim (caller holds lock)

      #ifdef ENABLE_SET_USAGE_HIST
      UInt64* m_set_usage_hist;
      #endif

   public:

      // constructors/destructors
      Cache(String name,
            String cfgname,
            core_id_t core_id,
            UInt32 num_sets,
            UInt32 associativity, UInt32 cache_block_size,
            String replacement_policy,
            cache_t cache_type,
            hash_t hash = CacheBase::HASH_MASK,
            FaultInjector *fault_injector = NULL,
            AddressHomeLookup *ahl = NULL);
      ~Cache();

      Lock& getSetLock(IntPtr addr);

      bool invalidateSingleLine(IntPtr addr);
      CacheBlockInfo* accessSingleLine(IntPtr addr,
            access_t access_type, Byte* buff, UInt32 bytes, SubsecondTime now, bool update_replacement);
      void insertSingleLine(IntPtr addr, Byte* fill_buff,
            bool* eviction, IntPtr* evict_addr,
            CacheBlockInfo* evict_block_info, Byte* evict_buff, SubsecondTime now, CacheCntlr *cntlr = NULL,
            bool is_prefetch_fill = false);
      CacheBlockInfo* peekSingleLine(IntPtr addr);

      bool isScratchpad() const { return m_scratchpad; }
      bool isScratchpadSwManaged() const { return m_scratchpad && m_spm_sw_managed; }
      bool noWriteback() const { return m_spm_no_writeback; }   // drop read-only/on-chip-only evicts

      CacheBlockInfo* peekBlock(UInt32 set_index, UInt32 way) const { return m_scratchpad ? NULL : m_sets[set_index]->peekBlock(way); }

      // Update Cache Counters
      void updateCounters(bool cache_hit);
      void updateHits(Core::mem_op_t mem_op_type, UInt64 hits);

      void enable() { m_enabled = true; }
      void disable() { m_enabled = false; }
};

template <class T>
UInt32 moduloHashFn(T key, UInt32 hash_fn_param, UInt32 num_buckets)
{
   return (key >> hash_fn_param) % num_buckets;
}

#endif /* CACHE_H */
