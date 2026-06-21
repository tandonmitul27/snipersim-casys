#include "simulator.h"
#include "cache.h"
#include "config.hpp"
#include "mem_component.h"
#include "log.h"
#include <algorithm>
#include <cstdlib>

// ---- Managed-region residency table (drives LLC-SPM vs DRAM-bypass routing) ----
SpmRegions&
SpmRegions::get()
{
   static SpmRegions instance;
   return instance;
}

static const char* spm_class_name(int k)
{
   switch (k) { case SPM_WEIGHT: return "weight"; case SPM_KV: return "kv"; case SPM_ACT: return "act"; }
   return "?";
}

void
SpmRegions::addRange(IntPtr base, UInt64 size, int klass)
{
   if (size == 0)
      return;
   if (klass < 0 || klass >= SPM_NCLASS)
      klass = SPM_WEIGHT;
   ScopedLock sl(m_lock);
   Range r; r.base = base; r.end = base + (IntPtr) size; r.klass = klass;
   m_ranges.push_back(r);
   // Keep sorted by base so classOf() can binary-search lock-free during the (read-only,
   // multi-threaded) region of interest -- all adds happen pre-ROI.
   std::sort(m_ranges.begin(), m_ranges.end(),
             [](const Range& a, const Range& b) { return a.base < b.base; });
   m_bytes[klass] += size;
   printf("[SPM] managed region #%zu (%s) registered: 0x%lx - 0x%lx (%lu KiB)\n",
          m_ranges.size(), spm_class_name(klass), (unsigned long) base,
          (unsigned long)(base + size), (unsigned long)(size / 1024));
}

int
SpmRegions::classOf(IntPtr addr) const
{
   // Lock-free binary search (ranges are non-overlapping tensors, sorted by base, and
   // stable during ROI). Find the last range with base <= addr, then check its end.
   const std::vector<Range>& r = m_ranges;
   size_t lo = 0, hi = r.size();
   while (lo < hi) { size_t mid = (lo + hi) / 2; if (addr < r[mid].base) hi = mid; else lo = mid + 1; }
   if (lo == 0) return -1;
   const Range& c = r[lo - 1];
   return (addr < c.end) ? c.klass : -1;
}

bool
SpmRegions::profilingEnabled() const
{
   static int en = -1;
   if (en < 0) en = (getenv("SPM_PROFILE") != NULL) ? 1 : 0;
   return en == 1;
}

void
SpmRegions::recordAccess(int component, int klass, bool hit)
{
   if (component < 0 || component >= NLEVEL || klass < 0 || klass >= SPM_NCLASS)
      return;
   if (hit) m_hit[component][klass]++;     // non-atomic: approximate ratios, no hot-path lock
   else     m_miss[component][klass]++;
}

void
SpmRegions::recordTiming(int klass, bool timely)
{
   if (klass < 0 || klass >= SPM_NCLASS)
      return;
   if (timely) m_timely[klass]++;          // resident AND complete: latency fully hidden
   else        m_late[klass]++;            // resident but prefetch still in flight: partial stall
}

void
SpmRegions::recordSpmMiss(int klass)
{
   if (klass < 0 || klass >= SPM_NCLASS)
      return;
   m_spm_miss[klass]++;
}

void
SpmRegions::printSummary() const
{
   ScopedLock sl(m_lock);
   UInt64 tot = 0;
   for (int c = 0; c < NLEVEL; ++c)
      for (int k = 0; k < SPM_NCLASS; ++k) tot += m_hit[c][k] + m_miss[c][k];
   if (tot == 0)
      return;   // nothing profiled this run
   printf("\n[SPM] per-level x per-class demand residency (what lives where):\n");
   printf("[SPM]   %-18s %-7s %14s %14s %9s\n", "level", "class", "hit", "miss", "hit%");
   for (int c = 0; c < NLEVEL; ++c)
   {
      for (int k = 0; k < SPM_NCLASS; ++k)
      {
         UInt64 h = m_hit[c][k], m = m_miss[c][k];
         if (h + m == 0) continue;
         double hr = 100.0 * h / (h + m);
         printf("[SPM]   %-18s %-7s %14lu %14lu %8.1f%%\n",
                MemComponentString((MemComponent::component_t) c), spm_class_name(k),
                (unsigned long) h, (unsigned long) m, hr);
      }
   }
   printf("[SPM]   managed bytes: weight=%lu KiB  kv=%lu KiB  act=%lu KiB\n",
          (unsigned long)(m_bytes[SPM_WEIGHT] / 1024), (unsigned long)(m_bytes[SPM_KV] / 1024),
          (unsigned long)(m_bytes[SPM_ACT] / 1024));
   printf("[SPM]   no-writeback: DRAM writebacks dropped = %lu lines (%lu KiB)\n",
          (unsigned long) m_wb_dropped, (unsigned long)(m_wb_dropped * 64 / 1024));

   // LLC-SPM timeliness: of all demand accesses, split into timely-hit / late-hit / miss.
   printf("[SPM] LLC-SPM timeliness (demand accesses: timely-hit / late-hit / miss):\n");
   printf("[SPM]   %-7s %12s %12s %12s %9s %9s\n", "class", "timely", "late", "miss", "cover%", "timely%");
   for (int k = 0; k < SPM_NCLASS; ++k)
   {
      UInt64 ti = m_timely[k], la = m_late[k], mi = m_spm_miss[k];
      UInt64 resident = ti + la;
      UInt64 total = resident + mi;
      if (total == 0) continue;
      double cover = 100.0 * resident / total;            // fraction resident (prefetched/in-SPM)
      double timely = resident ? 100.0 * ti / resident : 0.0;  // of resident, fraction complete-in-time
      printf("[SPM]   %-7s %12lu %12lu %12lu %8.1f%% %8.1f%%\n",
             spm_class_name(k), (unsigned long) ti, (unsigned long) la, (unsigned long) mi, cover, timely);
   }
}

SpmRegions::~SpmRegions() { printSummary(); }

// Cache class
// constructors/destructors
Cache::Cache(
   String name,
   String cfgname,
   core_id_t core_id,
   UInt32 num_sets,
   UInt32 associativity,
   UInt32 cache_block_size,
   String replacement_policy,
   cache_t cache_type,
   hash_t hash,
   FaultInjector *fault_injector,
   AddressHomeLookup *ahl)
:
   CacheBase(name, num_sets, associativity, cache_block_size, hash, ahl),
   m_enabled(false),
   m_num_accesses(0),
   m_num_hits(0),
   m_cache_type(cache_type),
   m_fault_injector(fault_injector),
   m_scratchpad(false),
   m_spm_sw_managed(true),
   m_spm_no_writeback(true),
   m_spm_capacity(0)
{
   m_scratchpad = Sim()->getCfg()->getBoolDefault(cfgname + "/scratchpad", false);

   if (m_scratchpad)
   {
      // Flat software-managed SRAM: capacity in lines = configured (sets x ways).
      // No CacheSet/replacement-policy structures are allocated; residency lives in
      // the m_spm_* hash map. Any address may occupy any slot => no conflict misses.
      m_spm_capacity = (UInt64) m_num_sets * m_associativity;
      m_spm_sw_managed = Sim()->getCfg()->getBoolDefault(cfgname + "/scratchpad_sw_managed", true);
      m_spm_no_writeback = Sim()->getCfg()->getBoolDefault(cfgname + "/scratchpad_no_writeback", true);
      m_set_info = NULL;
      m_sets = NULL;
      printf("[SPM] Cache '%s' = scratchpad: %" PRIu64 " lines (%" PRIu64 " KiB), flat/fully-associative, no sets/ways; "
             "sw_managed=%s (%s)\n",
             name.c_str(), m_spm_capacity, (m_spm_capacity * m_blocksize) / 1024,
             m_spm_sw_managed ? "true" : "false",
             m_spm_sw_managed ? "DMA fills pinned/no-auto-evict; demand misses bypass (no demand fill)"
                              : "plain flat fully-associative cache (LRU)");
   }
   else
   {
      m_set_info = CacheSet::createCacheSetInfo(name, cfgname, core_id, replacement_policy, m_associativity);
      m_sets = new CacheSet*[m_num_sets];
      for (UInt32 i = 0; i < m_num_sets; i++)
      {
         m_sets[i] = CacheSet::createCacheSet(cfgname, core_id, replacement_policy, m_cache_type, m_associativity, m_blocksize, m_set_info);
      }
   }

   #ifdef ENABLE_SET_USAGE_HIST
   m_set_usage_hist = new UInt64[m_num_sets];
   for (UInt32 i = 0; i < m_num_sets; i++)
      m_set_usage_hist[i] = 0;
   #endif
}

Cache::~Cache()
{
   #ifdef ENABLE_SET_USAGE_HIST
   printf("Cache %s set usage:", m_name.c_str());
   for (SInt32 i = 0; i < (SInt32) m_num_sets; i++)
      printf(" %" PRId64, m_set_usage_hist[i]);
   printf("\n");
   delete [] m_set_usage_hist;
   #endif

   if (m_scratchpad)
   {
      // m_spm_pool owns every block-info ever allocated (in-map + free list).
      for (std::vector<CacheBlockInfo*>::iterator it = m_spm_pool.begin(); it != m_spm_pool.end(); ++it)
         delete *it;
      m_spm_pool.clear();
      m_spm_free.clear();
      m_spm_lines.clear();
      return;
   }

   if (m_set_info)
      delete m_set_info;

   for (SInt32 i = 0; i < (SInt32) m_num_sets; i++)
      delete m_sets[i];
   delete [] m_sets;
}

CacheBlockInfo*
Cache::spmAllocBlock(IntPtr tag)
{
   // Caller holds m_spm_lock. Hand back a clean block-info, recycling from the free
   // list when possible so we never grow the heap unboundedly and never free in-use
   // objects. Mirrors the set-based cache's clone-into-a-fresh-block semantics.
   CacheBlockInfo* nb;
   if (!m_spm_free.empty())
   {
      nb = m_spm_free.back();
      m_spm_free.pop_back();
   }
   else
   {
      nb = CacheBlockInfo::create(m_cache_type);
      m_spm_pool.push_back(nb);
   }
   nb->invalidate();                                // tag=~0, cstate=INVALID
   nb->clearOption(CacheBlockInfo::PREFETCH);
   nb->clearOption(CacheBlockInfo::WARMUP);
   nb->setOwner(0);
   nb->setTag(tag);
   return nb;
}

std::list<IntPtr>&
Cache::spmListFor(int klass)
{
   // Caller holds m_spm_lock. The eviction list a queued line belongs to.
   if (!m_spm_sw_managed)
      return m_spm_lru;                 // hardware-cache ablation: one global LRU list
   return (klass == SPM_KV) ? m_spm_kvq : m_spm_wq;   // tiered: KV vs weight queues
}

void
Cache::spmTouch(IntPtr tag)
{
   // Caller holds m_spm_lock. LRU promote (only used in the !sw_managed ablation).
   std::unordered_map<IntPtr, SpmLine>::iterator it = m_spm_lines.find(tag);
   if (it == m_spm_lines.end() || !it->second.queued)
      return;
   m_spm_lru.erase(it->second.it);
   m_spm_lru.push_front(tag);
   it->second.it = m_spm_lru.begin();
}

void
Cache::spmEvictVictim(IntPtr victim_tag, bool* eviction, IntPtr* evict_addr, CacheBlockInfo* evict_block_info)
{
   // Caller holds m_spm_lock. Report the victim through the standard eviction out-params
   // (so the controller's coherent writeback/back-invalidate path runs) and remove it.
   std::unordered_map<IntPtr, SpmLine>::iterator vit = m_spm_lines.find(victim_tag);
   if (vit == m_spm_lines.end())
      return;
   SpmLine &v = vit->second;
   *eviction = true;
   evict_block_info->clone(v.info);                 // snapshot state for the writeback path
   *evict_addr = tagToAddress(victim_tag);
   v.info->invalidate();                            // mark INVALID so any stale holder reads I, not garbage
   m_spm_free.push_back(v.info);                     // recycle (never freed until dtor)
   if (v.queued)
      spmListFor(v.klass).erase(v.it);
   m_spm_lines.erase(vit);
}

Lock&
Cache::getSetLock(IntPtr addr)
{
   if (m_scratchpad)
      return m_spm_lock;

   IntPtr tag;
   UInt32 set_index;

   splitAddress(addr, tag, set_index);
   assert(set_index < m_num_sets);

   return m_sets[set_index]->getLock();
}

bool
Cache::invalidateSingleLine(IntPtr addr)
{
   if (m_scratchpad)
   {
      IntPtr tag = addr >> m_log_blocksize;
      ScopedLock sl(m_spm_lock);
      std::unordered_map<IntPtr, SpmLine>::iterator it = m_spm_lines.find(tag);
      if (it == m_spm_lines.end())
         return false;
      it->second.info->invalidate();
      m_spm_free.push_back(it->second.info);   // recycle, never free
      if (it->second.queued)
         spmListFor(it->second.klass).erase(it->second.it);
      m_spm_lines.erase(it);
      return true;
   }

   IntPtr tag;
   UInt32 set_index;

   splitAddress(addr, tag, set_index);
   assert(set_index < m_num_sets);

   return m_sets[set_index]->invalidate(tag);
}

CacheBlockInfo*
Cache::accessSingleLine(IntPtr addr, access_t access_type,
      Byte* buff, UInt32 bytes, SubsecondTime now, bool update_replacement)
{
   //assert((buff == NULL) == (bytes == 0));

   if (m_scratchpad)
   {
      // Flat lookup; data array is not modeled (as with m_blocks==NULL), only residency.
      IntPtr tag = addr >> m_log_blocksize;
      ScopedLock sl(m_spm_lock);
      std::unordered_map<IntPtr, SpmLine>::iterator it = m_spm_lines.find(tag);
      if (it == m_spm_lines.end())
         return NULL;
      // In sw-managed mode demand lines are FIFO (not promoted) so they cannot
      // linger; only the plain cache-mode ablation uses LRU recency.
      if (update_replacement && !m_spm_sw_managed)
         spmTouch(tag);
      return it->second.info;
   }

   IntPtr tag;
   UInt32 set_index;
   UInt32 line_index = -1;
   UInt32 block_offset;

   splitAddress(addr, tag, set_index, block_offset);

   CacheSet* set = m_sets[set_index];
   CacheBlockInfo* cache_block_info = set->find(tag, &line_index);

   if (cache_block_info == NULL)
      return NULL;

   if (access_type == LOAD)
   {
      // NOTE: assumes error occurs in memory. If we want to model bus errors, insert the error into buff instead
      if (m_fault_injector)
         m_fault_injector->preRead(addr, set_index * m_associativity + line_index, bytes, (Byte*)m_sets[set_index]->getDataPtr(line_index, block_offset), now);

      set->read_line(line_index, block_offset, buff, bytes, update_replacement);
   }
   else
   {
      set->write_line(line_index, block_offset, buff, bytes, update_replacement);

      // NOTE: assumes error occurs in memory. If we want to model bus errors, insert the error into buff instead
      if (m_fault_injector)
         m_fault_injector->postWrite(addr, set_index * m_associativity + line_index, bytes, (Byte*)m_sets[set_index]->getDataPtr(line_index, block_offset), now);
   }

   return cache_block_info;
}

void
Cache::insertSingleLine(IntPtr addr, Byte* fill_buff,
      bool* eviction, IntPtr* evict_addr,
      CacheBlockInfo* evict_block_info, Byte* evict_buff,
      SubsecondTime now, CacheCntlr *cntlr, bool is_prefetch_fill)
{
   if (m_scratchpad)
   {
      IntPtr tag = addr >> m_log_blocksize;
      ScopedLock sl(m_spm_lock);

      *eviction = false;
      *evict_addr = 0;

      (void) is_prefetch_fill;   // tier is driven by the line's class, not the fill source

      // Already resident? In-place refresh (no eviction, keep its tier/order).
      std::unordered_map<IntPtr, SpmLine>::iterator existing = m_spm_lines.find(tag);
      if (existing != m_spm_lines.end())
      {
         if (!m_spm_sw_managed)
            spmTouch(tag);
         return;
      }

      if (!m_spm_sw_managed)
      {
         // Ablation: plain flat fully-associative cache, global LRU over all lines.
         if (m_spm_lines.size() >= m_spm_capacity && !m_spm_lru.empty())
            spmEvictVictim(m_spm_lru.back(), eviction, evict_addr, evict_block_info);
         CacheBlockInfo* nb = spmAllocBlock(tag);
         SpmLine &ln = m_spm_lines[tag];
         ln.info = nb; ln.klass = SPM_WEIGHT; ln.queued = true;
         m_spm_lru.push_front(tag);
         ln.it = m_spm_lru.begin();
         return;
      }

      // ---- Software-managed SPM: class-tiered residency (Belady on the static schedule) ----
      int klass = SpmRegions::get().classOf(addr);
      if (klass < 0)
         klass = SPM_WEIGHT;             // managed-but-untyped => treat as a streamed weight

      // Evict only when physically full, lowest tier first: oldest WEIGHT (T2,
      // evict-after-use ring) before any KV (T1, only under deficit -> oldest token).
      // Activations (T0) are never auto-evicted.
      if (m_spm_lines.size() >= m_spm_capacity)
      {
         IntPtr victim = (IntPtr) -1;
         if (!m_spm_wq.empty())       victim = m_spm_wq.front();
         else if (!m_spm_kvq.empty()) victim = m_spm_kvq.front();
         if (victim != (IntPtr) -1)
            spmEvictVictim(victim, eviction, evict_addr, evict_block_info);
         // else: only activations resident -> allow a hair over capacity
      }

      CacheBlockInfo* nb = spmAllocBlock(tag);
      SpmLine &ln = m_spm_lines[tag];
      ln.info = nb; ln.klass = klass; ln.queued = false;
      if (klass == SPM_WEIGHT)    { m_spm_wq.push_back(tag);  ln.it = --m_spm_wq.end();  ln.queued = true; }
      else if (klass == SPM_KV)   { m_spm_kvq.push_back(tag); ln.it = --m_spm_kvq.end(); ln.queued = true; }
      // SPM_ACT: not queued => never auto-evicted
      return;
   }

   IntPtr tag;
   UInt32 set_index;
   splitAddress(addr, tag, set_index);

   CacheBlockInfo* cache_block_info = CacheBlockInfo::create(m_cache_type);
   cache_block_info->setTag(tag);

   m_sets[set_index]->insert(cache_block_info, fill_buff,
         eviction, evict_block_info, evict_buff, cntlr);
   *evict_addr = tagToAddress(evict_block_info->getTag());

   if (m_fault_injector) {
      // NOTE: no callback is generated for read of evicted data
      UInt32 line_index = -1;
      __attribute__((unused)) CacheBlockInfo* res = m_sets[set_index]->find(tag, &line_index);
      LOG_ASSERT_ERROR(res != NULL, "Inserted line no longer there?");

      m_fault_injector->postWrite(addr, set_index * m_associativity + line_index, m_sets[set_index]->getBlockSize(), (Byte*)m_sets[set_index]->getDataPtr(line_index, 0), now);
   }

   #ifdef ENABLE_SET_USAGE_HIST
   ++m_set_usage_hist[set_index];
   #endif

   delete cache_block_info;
}


// Single line cache access at addr
CacheBlockInfo*
Cache::peekSingleLine(IntPtr addr)
{
   if (m_scratchpad)
   {
      IntPtr tag = addr >> m_log_blocksize;
      ScopedLock sl(m_spm_lock);
      std::unordered_map<IntPtr, SpmLine>::iterator it = m_spm_lines.find(tag);
      return it == m_spm_lines.end() ? NULL : it->second.info;
   }

   IntPtr tag;
   UInt32 set_index;
   splitAddress(addr, tag, set_index);

   return m_sets[set_index]->find(tag);
}

void
Cache::updateCounters(bool cache_hit)
{
   if (m_enabled)
   {
      m_num_accesses ++;
      if (cache_hit)
         m_num_hits ++;
   }
}

void
Cache::updateHits(Core::mem_op_t mem_op_type, UInt64 hits)
{
   if (m_enabled)
   {
      m_num_accesses += hits;
      m_num_hits += hits;
   }
}
