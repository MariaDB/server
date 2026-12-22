/*
   Copyright (c) 2024, 2026, MariaDB plc.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA
*/

#include <my_global.h>
#include <scope.h>
#include <my_atomic_wrapper.h>
#include <my_cpu.h>                             // my_prefetch()
#include <algorithm>                            // std::sort()
#include "key.h"                                // key_copy()
#include "create_options.h"
#include "table_cache.h"
#include "hlindex.h"
#include "vector_mhnsw.h"
#include "sql_show.h"                           // get_all_tables, etc
#include "sql_acl.h"                            // get_column_grant

/*
  Use gcc function multiversioning to optimize for a specific CPU with run-time
  detection. Works only for x86, for other architectures we provide only one
  implementation for now.
*/
#define DEFAULT_IMPLEMENTATION
#if __GNUC__ > 7 && defined(__GLIBC__)
#ifdef __x86_64__
#ifdef HAVE_IMMINTRIN_H
#include <immintrin.h>
#undef DEFAULT_IMPLEMENTATION
#define DEFAULT_IMPLEMENTATION    __attribute__ ((target ("default")))
#define AVX2_IMPLEMENTATION __attribute__ ((target ("avx2,avx,fma")))
#if __GNUC__ > 9
#define AVX512_IMPLEMENTATION __attribute__ ((target ("avx512f,avx512bw")))
#endif
#endif
#endif
#ifdef __aarch64__
#include <arm_neon.h>
#undef DEFAULT_IMPLEMENTATION
#define NEON_IMPLEMENTATION
#endif
#endif
#if defined __powerpc64__ && defined __VSX__
#include <altivec.h>
#define POWER_IMPLEMENTATION
#endif

// distance can be a little bit < 0 because of fast math
static constexpr float NEAREST = -1.0f;

// Algorithm parameters
static constexpr float leniency= 1.1f;
static constexpr uint ef_construction= 10;
static constexpr uint max_ef= 10000;
static constexpr size_t subdist_part= 192;
static constexpr float subdist_margin= 1.05f;
static constexpr double subdist_stddev_threshold= 0.05;  // 3σ, p>99.9%
static constexpr ulonglong subdist_stddev_valid= 10000;  // sufficient

// Parameters for parallel bulk index construction
static constexpr ha_rows bulk_min_rows_per_worker= 1000;
static constexpr double bulk_min_nodes_per_layer_per_worker= 10;
static constexpr uint bulk_lock_slots_per_worker= 8;

static bool maybe_use_subdist(size_t dims) { return dims >= subdist_part * 2; }

/*
 The class below can assume normal distribution and only collect
 M1 and M2, or go beyond that and collect M3 and M4 to account
 for non-gaussian. The second mode is useful for research and tuning,
 but M2 is all we need in production for now.
*/
#define STATS_NON_GAUSSIAN 0 /* 0 for no, 3 for yes */
struct stats_collector
{
  ulonglong n= 0;
  double M1= 0, M2= 0, M3= 0, M4= 0;
  void add(ulonglong nB, double M1B, double M2B, double M3B, double M4B)
  { // parallel Welford's online algorithm
    ulonglong nA= n;
    n+= nB;
    double d= M1B-M1, dn= d/n, t1= d*dn*nA*nB;
    M1+= dn*nB;
#if STATS_NON_GAUSSIAN
    M4+= M4B + t1*dn*dn*(nA*nA-nA*nB+nB*nB)
             + 6*dn*dn*(nA*nA*M2B+nB*nB*M2)
             + 4*dn*(nA*M3B-nB*M3);
    M3+= M3B + dn*t1*(nA-nB) + 3*dn*(nA*M2B-nB*M2)
#endif
    M2+= t1;
  }
  void add(double x) { if (std::isfinite(x)) add(1, x, 0, 0, 0); }
  void add(const stats_collector &b) { if (b.n) add(b.n, b.M1, b.M2, b.M3, b.M4); }
  double mean() { return M1; }
  double stddev() { return std::sqrt(M2/n); }
  double skewness() { return M3/M2/stddev(); }
  double kurtosis() { return n*M4/M2/M2 - STATS_NON_GAUSSIAN; }
  double quantile(double z) // Cornish–Fisher expansion
  {
    return mean() + stddev() * (z +
             skewness() / 6 * (z*z-1) +
             kurtosis() / 24 * (z*z*z-3*z) -
             skewness() * skewness() / 36 * (2*z*z*z-5*z));
  }
};

/*
  graph related statistical data. stored in MHNSW_Share.
  copied from ctx to a local structure under a lock.
*/
struct Stats
{
  float diameter= 0;
  size_t graph_size= 0;          // nodes inserted, for the progress report
  stats_collector subdist;
};


static ulonglong mhnsw_max_cache_size;
static MYSQL_SYSVAR_ULONGLONG(max_cache_size, mhnsw_max_cache_size,
       PLUGIN_VAR_RQCMDARG, "Upper limit for one MHNSW vector index cache",
       nullptr, nullptr, 1024*1024*1024, 1024*1024, SIZE_T_MAX, 1);
static MYSQL_THDVAR_UINT(ef_search, PLUGIN_VAR_RQCMDARG,
       "Larger values mean slower SELECTs but more accurate results. "
       "Defines the minimal number of result candidates to look for in the "
       "vector index for ORDER BY ... LIMIT N queries. The search will never "
       "search for less rows than that, even if LIMIT is smaller",
       nullptr, nullptr, 20, 1, max_ef, 1);
static MYSQL_THDVAR_UINT(default_m, PLUGIN_VAR_RQCMDARG,
       "Larger values mean slower SELECTs and INSERTs, larger index size "
       "and higher memory consumption but more accurate results",
       nullptr, nullptr, 6, 3, 127, 1);

enum metric_type : uint { EUCLIDEAN, COSINE };
static const char *distance_names[]= { "euclidean", "cosine", nullptr };
static TYPELIB distances= CREATE_TYPELIB_FOR(distance_names);
static MYSQL_THDVAR_ENUM(default_distance, PLUGIN_VAR_RQCMDARG,
       "Distance function to build the vector index for",
       nullptr, nullptr, EUCLIDEAN, &distances);

struct ha_index_option_struct
{
  ulonglong M; // option struct does not support uint
  metric_type metric;
};

enum Graph_table_fields {
  FIELD_LAYER, FIELD_TREF, FIELD_VEC, FIELD_NEIGHBORS
};
enum Graph_table_indices {
  IDX_TREF, IDX_LAYER
};

class MHNSW_Share;
class FVectorNode;

/*
  One vector, an array of coordinates in ctx->vec_len dimensions
*/
#pragma pack(push, 1)
struct FVector
{
  static constexpr size_t data_header= sizeof(float);
  static constexpr size_t alloc_header= data_header + sizeof(float)*2;

  float abs2, subabs2, scale;
  int16_t dims[4];

  uchar *data() const { return (uchar*)(&scale); }

  static size_t data_size(size_t n)
  { return data_header + n*2; }

  static size_t data_to_value_size(size_t data_size)
  { return (data_size - data_header)*2; }

  static const FVector *create(const MHNSW_Share *ctx, void *mem, const void *src);

  void postprocess(bool use_subdist, size_t vec_len)
  {
    int16_t *d= dims;
    fix_tail(vec_len);
    if (use_subdist)
    {
      subabs2= scale * scale * dot_product(d, d, subdist_part) / 2;
      d+= subdist_part;
      vec_len-= subdist_part;
    }
    else
      subabs2= 0;
    abs2= subabs2 + scale * scale * dot_product(d, d, vec_len) / 2;
  }

#ifdef AVX2_IMPLEMENTATION
  /************* AVX2 *****************************************************/
  static constexpr size_t AVX2_bytes= 256/8;
  static constexpr size_t AVX2_dims= AVX2_bytes/sizeof(int16_t);
  static_assert(subdist_part % AVX2_dims == 0);

  AVX2_IMPLEMENTATION
  static float dot_product(const int16_t *v1, const int16_t *v2, size_t len)
  {
    typedef float v8f __attribute__((vector_size(AVX2_bytes)));
    union { v8f v; __m256 i; } tmp;
    __m256i *p1= (__m256i*)v1;
    __m256i *p2= (__m256i*)v2;
    v8f d= {0};
    for (size_t i= 0; i < (len + AVX2_dims-1)/AVX2_dims; p1++, p2++, i++)
    {
      tmp.i= _mm256_cvtepi32_ps(_mm256_madd_epi16(*p1, *p2));
      d+= tmp.v;
    }
    return d[0] + d[1] + d[2] + d[3] + d[4] + d[5] + d[6] + d[7];
  }

  AVX2_IMPLEMENTATION
  static size_t alloc_size(size_t n)
  { return alloc_header + MY_ALIGN(n*2, AVX2_bytes) + AVX2_bytes - 1; }

  AVX2_IMPLEMENTATION
  static FVector *align_ptr(void *ptr)
  { return (FVector*)(MY_ALIGN(((intptr)ptr) + alloc_header, AVX2_bytes)
                      - alloc_header); }

  AVX2_IMPLEMENTATION
  void fix_tail(size_t vec_len)
  {
    bzero(dims + vec_len, (MY_ALIGN(vec_len, AVX2_dims) - vec_len)*2);
  }
#endif

#ifdef AVX512_IMPLEMENTATION
  /************* AVX512 ****************************************************/
  static constexpr size_t AVX512_bytes= 512/8;
  static constexpr size_t AVX512_dims= AVX512_bytes/sizeof(int16_t);
  static_assert(subdist_part % AVX512_dims == 0);

  AVX512_IMPLEMENTATION
  static float dot_product(const int16_t *v1, const int16_t *v2, size_t len)
  {
    __m512i *p1= (__m512i*)v1;
    __m512i *p2= (__m512i*)v2;
    __m512 d= _mm512_setzero_ps();
    for (size_t i= 0; i < (len + AVX512_dims-1)/AVX512_dims; p1++, p2++, i++)
      d= _mm512_add_ps(d, _mm512_cvtepi32_ps(_mm512_madd_epi16(*p1, *p2)));
    return _mm512_reduce_add_ps(d);
  }

  AVX512_IMPLEMENTATION
  static size_t alloc_size(size_t n)
  { return alloc_header + MY_ALIGN(n*2, AVX512_bytes) + AVX512_bytes - 1; }

  AVX512_IMPLEMENTATION
  static FVector *align_ptr(void *ptr)
  { return (FVector*)(MY_ALIGN(((intptr)ptr) + alloc_header, AVX512_bytes)
                      - alloc_header); }

  AVX512_IMPLEMENTATION
  void fix_tail(size_t vec_len)
  {
    bzero(dims + vec_len, (MY_ALIGN(vec_len, AVX512_dims) - vec_len)*2);
  }
#endif


/*
  ARM NEON implementation. A microbenchmark shows 1.7x dot_product() performance
  improvement compared to regular -O2/-O3 builds and 2.4x compared to builds
  with auto-vectorization disabled.

  There seem to be no performance difference between vmull+vmull_high and
  vmull+vmlal2_high implementations.
*/

#ifdef NEON_IMPLEMENTATION
  static constexpr size_t NEON_bytes= 128 / 8;
  static constexpr size_t NEON_dims= NEON_bytes / sizeof(int16_t);
  static_assert(subdist_part % NEON_dims == 0);

  static float dot_product(const int16_t *v1, const int16_t *v2, size_t len)
  {
    int64_t d= 0;
    for (size_t i= 0; i < (len + NEON_dims - 1) / NEON_dims; i++)
    {
      int16x8_t p1= vld1q_s16(v1);
      int16x8_t p2= vld1q_s16(v2);
      d+= vaddlvq_s32(vmull_s16(vget_low_s16(p1), vget_low_s16(p2))) +
          vaddlvq_s32(vmull_high_s16(p1, p2));
      v1+= NEON_dims;
      v2+= NEON_dims;
    }
    return static_cast<float>(d);
  }

  static size_t alloc_size(size_t n)
  { return alloc_header + MY_ALIGN(n * 2, NEON_bytes) + NEON_bytes - 1; }

  static FVector *align_ptr(void *ptr)
  { return (FVector*) (MY_ALIGN(((intptr) ptr) + alloc_header, NEON_bytes)
                       - alloc_header); }

  void fix_tail(size_t vec_len)
  {
    bzero(dims + vec_len, (MY_ALIGN(vec_len, NEON_dims) - vec_len) * 2);
  }
#endif

#ifdef POWER_IMPLEMENTATION
  /************* POWERPC *****************************************************/
  static constexpr size_t POWER_bytes= 128 / 8; // Assume 128-bit vector width
  static constexpr size_t POWER_dims= POWER_bytes / sizeof(int16_t);
  static_assert(subdist_part % POWER_dims == 0);

  static float dot_product(const int16_t *v1, const int16_t *v2, size_t len)
  {
    // Using vector long long for int64_t accumulation
    vector long long ll_sum= {0, 0};
    // Round up to process full vector, including padding
    size_t base= ((len + POWER_dims - 1) / POWER_dims) * POWER_dims;

    #pragma GCC unroll 4
    for (size_t i= 0; i < base; i+= POWER_dims)
    {
      vector short x= vec_ld(0, &v1[i]);
      vector short y= vec_ld(0, &v2[i]);

      // Vectorized multiplication using vec_mule() and vec_mulo()
      vector int product_hi= vec_mule(x, y);
      vector int product_lo= vec_mulo(x, y);

      // Extend vector int to vector long long for accumulation
      vector long long llhi1= vec_unpackh(product_hi);
      vector long long llhi2= vec_unpackl(product_hi);
      vector long long lllo1= vec_unpackh(product_lo);
      vector long long lllo2= vec_unpackl(product_lo);

      ll_sum+= llhi1 + llhi2 + lllo1 + lllo2;
    }

    return static_cast<float>(static_cast<int64_t>(ll_sum[0]) +
                              static_cast<int64_t>(ll_sum[1]));
  }

  static size_t alloc_size(size_t n)
  {
    return alloc_header + MY_ALIGN(n * 2, POWER_bytes) + POWER_bytes - 1;
  }

  static FVector *align_ptr(void *ptr)
  {
    return (FVector*)(MY_ALIGN(((intptr)ptr) + alloc_header, POWER_bytes)
                    - alloc_header);
  }

  void fix_tail(size_t vec_len)
  {
    bzero(dims + vec_len, (MY_ALIGN(vec_len, POWER_dims) - vec_len) * 2);
  }
#undef DEFAULT_IMPLEMENTATION
#endif

  /************* no-SIMD default ******************************************/
#ifdef DEFAULT_IMPLEMENTATION
  DEFAULT_IMPLEMENTATION
  static float dot_product(const int16_t *v1, const int16_t *v2, size_t len)
  {
    int64_t d= 0;
    for (size_t i= 0; i < len; i++)
      d+= int32_t(v1[i]) * int32_t(v2[i]);
    return static_cast<float>(d);
  }

  DEFAULT_IMPLEMENTATION
  static size_t alloc_size(size_t n) { return alloc_header + n*2; }

  DEFAULT_IMPLEMENTATION
  static FVector *align_ptr(void *ptr) { return (FVector*)ptr; }

  DEFAULT_IMPLEMENTATION
  void fix_tail(size_t) { }
#endif

  float distance_to(const FVector *other, size_t vec_len) const
  {
    return abs2 + other->abs2 - scale * other->scale *
           dot_product(dims, other->dims, vec_len);
  }

  float distance_greater_than(const FVector *other, size_t vec_len, float than,
                              Stats *stats) const
  {
    float k = scale * other->scale;
    float dp= dot_product(dims, other->dims, subdist_part);
    float subdist= (subabs2 + other->subabs2 - k * dp)/subdist_part*vec_len;
    if (subdist > than)
      return subdist;
    dp+= dot_product(dims+subdist_part, other->dims+subdist_part,
                     vec_len - subdist_part);
    float dist= abs2 + other->abs2 - k * dp;
    stats->subdist.add(subdist/dist);
    return dist;
  }
};
#pragma pack(pop)

/*
  An array of pointers to graph nodes

  It's mainly used to store all neighbors of a given node on a given layer.

  An array is fixed size, 2*M for the zero layer, M for other layers
  see MHNSW_Share::max_neighbors().

  Also used as a simply array of nodes in search_layer, the array size
  then is defined by ef or efConstruction.
*/
struct Neighborhood: public Sql_alloc
{
  /*
    A pointer to FVectorNode used in the parallel bulk build mode.
    BulkLink uses Atomic_acq_rel, so that a thread that loads a link
    would see all links that were stored before it
  */
  using BulkLink= Atomic_acq_rel<FVectorNode *>;
  static_assert(sizeof(BulkLink) == sizeof(FVectorNode *));
  static_assert(alignof(BulkLink) == alignof(FVectorNode *));

  union
  {
    FVectorNode **links;
    BulkLink *bulk_links;
  };
  size_t num; // not atomic, as bulk mode is only using it under lock_node

  FVectorNode **init(FVectorNode **ptr, size_t n)
  {
    num= 0;
    links= ptr;
    bzero(ptr, n*sizeof(*ptr)); // bulk mode reads a list up to the first nullptr
    return ptr + n;
  }
};

/* how to execute distance_greater_than() */
enum dgt_mode { NOSTAT_NOSUBDIST, STAT_NOSUBDIST, STAT_SUBDIST };

/*
  One node in a graph = one row in the graph table

  stores a vector itself, ref (= position) in the graph (= hlindex)
  table, a ref in the main table, and an array of Neighborhood's, one
  per layer.

  It's lazily initialized, may know only gref, everything else is
  loaded on demand.

  On the other hand, on INSERT the new node knows everything except
  gref - which only becomes known after ha_write_row.

  Allocated on memroot in two chunks. One is the same size for all nodes
  and stores FVectorNode object, gref, tref, and vector. The second
  stores neighbors, all Neighborhood's together, its size depends
  on the number of layers this node is on.

  There can be millions of nodes in the cache and the cache size
  is constrained by mhnsw_max_cache_size, so every byte matters here
*/
#pragma pack(push, 1)
class FVectorNode
{
private:
  MHNSW_Share *ctx;

  const FVector *make_vec(const void *v);
  int alloc_neighborhood(uint8_t layer);
public:
  const FVector *vec= nullptr;
  Neighborhood *neighbors= nullptr;
  uint8_t max_layer;
  bool stored:1, deleted:1;
  bool dirty:1; // was modified in MHNSW_Trx, tell MHNSW_Share to reload it

  FVectorNode(MHNSW_Share *ctx_, const void *gref_);
  FVectorNode(MHNSW_Share *ctx_, const void *tref_, uint8_t layer,
              const void *vec_);
  float distance_to(const FVector *other) const;
  float distance_greater_than(const FVector *other, float than, dgt_mode mode,
                              Stats *stats) const;
  int load(TABLE *graph);
  int load_from_record(TABLE *graph);
  int save(TABLE *graph);
  size_t tref_len() const;
  size_t gref_len() const;
  uchar *gref() const;
  uchar *tref() const;
  void push_neighbor(size_t layer, FVectorNode *v);

  static const uchar *get_key(const void *elem, size_t *key_len, my_bool);
};
#pragma pack(pop)

struct Search_context;
struct MHNSW_Bulk_context;

class mhnsw_index : public hlindex
{
public:
  Search_context *context;
  MHNSW_Bulk_context *bulk;

  mhnsw_index(TABLE *t) : hlindex(t), context(nullptr), bulk(nullptr) { }

  int insert_row(TABLE *tbl, KEY *keyinfo) override;
  int read_first(TABLE *tbl, KEY *keyinfo, const uchar *value,
                 size_t value_len, ulonglong limit, bool ref_only) override;
  int read_next(TABLE *tbl) override;
  int read_end(TABLE *tbl) override;
  int delete_row(TABLE *tbl, const uchar *rec, KEY *keyinfo) override;
  int delete_all(TABLE *tbl, KEY *keyinfo, bool truncate) override;
  int start_bulk_insert(TABLE *tbl, KEY *keyinfo, ha_rows rows) override;
  int end_bulk_insert(TABLE *tbl, KEY *keyinfo, bool discard) override;

  bool reading() override { return context; }

private:
  int bulk_insert_row(TABLE *tbl, KEY *keyinfo);
};

class mhnsw_share : public hlindex_share
{
public:
  MHNSW_Share *ctx;
  mhnsw_share(TABLE_SHARE *s) : hlindex_share(s), ctx(nullptr) {}
  ~mhnsw_share();

  hlindex *create(TABLE *table, MEM_ROOT *mem_root) override
  { return new (mem_root) mhnsw_index(table); }
};

/*
  Shared algorithm context. The graph.

  Stored in TABLE_SHARE and on TABLE_SHARE::mem_root.
  Stores the complete graph in MHNSW_Share::root,
  The mapping gref->FVectorNode is in the node_cache.
  Both root and node_cache are protected by a cache_lock, but it's
  needed when loading nodes and is not used when the whole graph is in memory.
  Graph can be traversed concurrently by different threads, as traversal
  changes neither nodes nor the ctx.
  Nodes can be loaded concurrently by different threads, this is protected
  by a partitioned node_lock.
  reference counter allows flushing the graph without interrupting
  concurrent searches.
  MyISAM automatically gets exclusive write access because of the TL_WRITE,
  but InnoDB has to use a dedicated ctx->commit_lock for that
*/
class MHNSW_Share : public Sql_alloc
{
  mysql_mutex_t cache_lock;     // for node_cache and stats
  mysql_mutex_t default_node_lock[8];  // XXX how to choose the best value here?
  mysql_mutex_t *node_lock= default_node_lock;
  uint node_locks= array_elements(default_node_lock);

  static void init_node_locks(mysql_mutex_t *locks, uint n)
  {
    for (uint i=0; i < n; i++)
      mysql_mutex_init(PSI_INSTRUMENT_ME, locks + i, MY_MUTEX_INIT_SLOW);
  }
  static void destroy_node_locks(mysql_mutex_t *locks, uint n)
  {
    for (uint i=0; i < n; i++)
      mysql_mutex_destroy(locks + i);
  }

  void cache_internal(FVectorNode *node)
  {
    DBUG_ASSERT(node->stored);
    node_cache.insert(node);
  }
  void *alloc_node_internal()
  {
    return alloc_root(&root, sizeof(FVectorNode) + gref_len + tref_len
                      + FVector::alloc_size(vec_len));
  }

protected:
  std::atomic<uint> refcnt{0};
  MEM_ROOT root;
  Stats stats;
  Hash_set<FVectorNode> node_cache{PSI_INSTRUMENT_MEM, FVectorNode::get_key};

public:
  ulonglong version= 0;                 // protected by commit_lock
  mysql_rwlock_t commit_lock;

  size_t vec_len= 0;
  size_t byte_len= 0;
  FVectorNode *start= 0;
  const uint tref_len;
  const uint gref_len;
  const uint M;
  metric_type metric;
  bool use_subdist;
  bool bulk_active=false;
  MHNSW_Share(TABLE *t)
    : tref_len(t->file->ref_length), gref_len(t->hli->table->file->ref_length),
      M(static_cast<uint>(t->s->key_info[t->s->keys].option_struct->M)),
      metric(t->s->key_info[t->s->keys].option_struct->metric)
  {
    mysql_rwlock_init(PSI_INSTRUMENT_ME, &commit_lock);
    mysql_mutex_init(PSI_INSTRUMENT_ME, &cache_lock, MY_MUTEX_INIT_FAST);
    init_node_locks(default_node_lock, array_elements(default_node_lock));
    init_alloc_root(PSI_INSTRUMENT_MEM, &root, 1024*1024, 0, MYF(0));
  }

  virtual ~MHNSW_Share()
  {
    free_bulk_node_locks();
    free_root(&root, MYF(0));
    mysql_rwlock_destroy(&commit_lock);
    mysql_mutex_destroy(&cache_lock);
    destroy_node_locks(default_node_lock, array_elements(default_node_lock));
  }

  /* Replaces the default node locks with n locks for the bulk build */
  bool alloc_bulk_node_locks(uint n)
  {
    DBUG_ASSERT(node_lock == default_node_lock);
    auto locks= (mysql_mutex_t*) my_malloc(PSI_INSTRUMENT_MEM,
                                   n * sizeof(mysql_mutex_t), MYF(MY_WME));
    if (!locks)
      return true;
    init_node_locks(locks, n);
    node_lock= locks;
    node_locks= n;
    return false;
  }

  void free_bulk_node_locks()
  {
    if (node_lock == default_node_lock)
      return;
    destroy_node_locks(node_lock, node_locks);
    my_free(node_lock);
    node_lock= default_node_lock;
    node_locks= array_elements(default_node_lock);
  }

  uint node_lock_ticket(FVectorNode *ptr) const
  {
    my_hasher_st hasher= my_hasher_mysql5x();
    my_hash_sort_bin(&hasher, 0, (uchar*)&ptr, sizeof(ptr));
    return hasher.m_nr1 % node_locks;
  }

  uint lock_node(FVectorNode *ptr)
  {
    uint ticket= node_lock_ticket(ptr);
    mysql_mutex_lock(node_lock + ticket);
    return ticket;
  }

  bool try_lock_node(FVectorNode *ptr, uint &ticket)
  {
    ticket= node_lock_ticket(ptr);
    return mysql_mutex_trylock(node_lock + ticket) == 0;
  }

  void unlock_node(uint ticket)
  {
    mysql_mutex_unlock(node_lock + ticket);
  }

  void assert_node_locked(uint ticket)
  {
    mysql_mutex_assert_owner(node_lock + ticket);
  }

  void assert_node_unlocked(FVectorNode *ptr)
  {
    mysql_mutex_assert_not_owner(node_lock + node_lock_ticket(ptr));
  }

  uint max_neighbors(size_t layer) const
  {
    return (layer ? 1 : 2) * M; // heuristic from the paper
  }

  void set_lengths(size_t len)
  {
    byte_len= len;
    vec_len= len / sizeof(float);
    use_subdist= maybe_use_subdist(vec_len);
  }

  size_t cache_size()
  {
    return root_size(&root);
  }

  static int acquire(MHNSW_Share **ctx, TABLE *table, bool for_update);
  static MHNSW_Share *get_from_share(TABLE_SHARE *share, TABLE *table);

  virtual void reset(TABLE_SHARE *share)
  {
    share->lock_share();
    auto hlis= static_cast<mhnsw_share*>(share->hls);
    if (hlis->ctx == this)
    {
      hlis->ctx= nullptr;
      --refcnt;
    }
    share->unlock_share();
  }

  void release(TABLE *table)
  {
    return release(table->file->has_transactions(), table->s);
  }

  virtual void release(bool can_commit, TABLE_SHARE *share)
  {
    if (can_commit)
      mysql_rwlock_unlock(&commit_lock);
    if (cache_size() > mhnsw_max_cache_size)
      reset(share);
    if (--refcnt == 0)
      this->~MHNSW_Share(); // XXX reuse
  }

  virtual MHNSW_Share *dup(bool can_commit)
  {
    refcnt++;
    if (can_commit)
      mysql_rwlock_rdlock(&commit_lock);
    return this;
  }

  FVectorNode *get_node(const void *gref)
  {
    mysql_mutex_lock(&cache_lock);
    FVectorNode *node= node_cache.find(gref, gref_len);
    if (!node)
    {
      node= new (alloc_node_internal()) FVectorNode(this, gref);
      cache_internal(node);
    }
    mysql_mutex_unlock(&cache_lock);
    return node;
  }

  /* used on INSERT, gref isn't known, so cannot cache the node yet */
  void *alloc_node()
  {
    mysql_mutex_lock(&cache_lock);
    auto p= alloc_node_internal();
    mysql_mutex_unlock(&cache_lock);
    return p;
  }

  /* explicitly cache the node after alloc_node() */
  void cache_node(FVectorNode *node)
  {
    mysql_mutex_lock(&cache_lock);
    cache_internal(node);
    mysql_mutex_unlock(&cache_lock);
  }

  /* find the node without creating, only used on merging trx->ctx */
  FVectorNode *find_node(const void *gref)
  {
    mysql_mutex_lock(&cache_lock);
    FVectorNode *node= node_cache.find(gref, gref_len);
    mysql_mutex_unlock(&cache_lock);
    return node;
  }

  void *alloc_neighborhood(size_t max_layer)
  {
    mysql_mutex_lock(&cache_lock);
    auto p= alloc_root(&root, sizeof(Neighborhood)*(max_layer+1) +
             sizeof(FVectorNode*)*M*(max_layer + 2));
    mysql_mutex_unlock(&cache_lock);
    return p;
  }

  dgt_mode read_stats(Stats *out)
  {
    mysql_mutex_lock(&cache_lock);
    *out= stats;
    mysql_mutex_unlock(&cache_lock);
    if (use_subdist)
    {
      if (out->subdist.n > subdist_stddev_valid)
        return out->subdist.stddev() < subdist_stddev_threshold
               ? STAT_SUBDIST : NOSTAT_NOSUBDIST;
      else
        return STAT_NOSUBDIST;
    }
    return NOSTAT_NOSUBDIST;
  }

  void add_to_stats(const Stats &addend)
  {
    mysql_mutex_lock(&cache_lock);
    stats.diameter= std::max(stats.diameter, addend.diameter);
    stats.graph_size+= addend.graph_size;
    stats.subdist.add(addend.subdist);
    mysql_mutex_unlock(&cache_lock);
  }

  void get_cache_info(size_t *nodes, size_t *mem_size)
  {
    mysql_mutex_lock(&cache_lock);
    *nodes= node_cache.size();
    *mem_size= cache_size();
    mysql_mutex_unlock(&cache_lock);
  }
};

mhnsw_share::~mhnsw_share()
{
  if (ctx)
  {
    ctx->~MHNSW_Share();
    ctx= nullptr;
  }
}

/*
  This is a non-shared context that exists within one transaction.

  At the end of the transaction it's either discarded (on rollback)
  or merged into the shared ctx (on commit).

  trx's are stored in thd->ha_data[] in a single-linked list,
  one instance of trx per TABLE_SHARE and allocated on the
  thd->transaction->mem_root
*/
class MHNSW_Trx : public MHNSW_Share
{
public:
  MDL_ticket *table_id;
  bool list_of_nodes_is_lost= false;
  MHNSW_Trx *next= nullptr;

  MHNSW_Trx(TABLE *table) : MHNSW_Share(table), table_id(table->mdl_ticket) {}
  void reset(TABLE_SHARE *) override
  {
    node_cache.clear();
    free_root(&root, MYF(0));
    start= nullptr;
    list_of_nodes_is_lost= true;
  }
  void release(bool, TABLE_SHARE *) override
  {
    if (--refcnt == 0 && cache_size() > mhnsw_max_cache_size)
      reset(nullptr);
  }

  virtual MHNSW_Share *dup(bool) override
  {
    refcnt++;
    return this;
  }

  static MHNSW_Trx *get_from_thd(TABLE *table, bool for_update);

  // it's okay in a transaction-local cache, there's no concurrent access
  Hash_set<FVectorNode> &get_cache() { return node_cache; }

  static int do_commit(THD *thd, bool);
  static int do_savepoint_rollback(THD *thd, void *);
  static int do_rollback(THD *thd, bool);
  static int do_prepare(THD *thd, bool);
};

static ha_create_table_option mhnsw_index_options[]=
{
  HA_IOPTION_SYSVAR("m", M, default_m),
  HA_IOPTION_SYSVAR("distance", metric, default_distance),
  HA_IOPTION_END
};

static const LEX_CSTRING mhnsw_table_def(THD *thd, uint ref_length)
{
  constexpr int max_ref_length= 256; // arbitrary limit < max key length
  if (ref_length > max_ref_length)
  {
    my_printf_error(ER_TOO_LONG_KEY, "Primary key was too long for vector "
                    "indexes, max length is %d bytes", MYF(0), max_ref_length);
    return { nullptr, 0 };
  }
  const char templ[]="CREATE TABLE i (                   "
                     "  layer tinyint not null,          "
                     "  tref varbinary(%u),              "
                     "  vec blob not null,               "
                     "  neighbors blob not null,         "
                     "  unique (tref),                   "
                     "  key (layer))                     ";
  size_t len= sizeof(templ) + 32;
  char *s= thd->alloc(len);
  len= my_snprintf(s, len, templ, ref_length);
  return {s, len};
}

static struct hlindexton mhnsw_hliton=
{
  {0, 0, 0,
  nullptr,                        /* close_connection */
  [](THD *, void *){ return 0; }, /* savepoint_set */
  MHNSW_Trx::do_savepoint_rollback,
  [](THD *thd){ return true; },   /*savepoint_rollback_can_release_mdl*/
  nullptr,                        /*savepoint_release*/
  MHNSW_Trx::do_commit, MHNSW_Trx::do_rollback,
  MHNSW_Trx::do_prepare,          /* prepare */
  nullptr,                        /* recover */
  nullptr, nullptr,               /* commit/rollback_by_xid */
  nullptr, nullptr,               /* recover_rollback_by_xid/recovery_done */
  nullptr, nullptr, nullptr,      /* snapshot, commit/prepare_ordered */
  nullptr, nullptr},              /* checkpoint, versioned */
  mhnsw_index_options,            /* options */
  mhnsw_table_def,                /* table_def */
  [](TABLE_SHARE *s, MEM_ROOT *mem_root) -> hlindex_share* { /* create */
    return new (mem_root) mhnsw_share(s);
  },
  [](KEY *k) -> uint { return k->option_struct->metric; } /* uses_distance */
};

int MHNSW_Trx::do_savepoint_rollback(THD *thd, void *)
{
  for (auto trx= static_cast<MHNSW_Trx*>(thd_get_ha_data(thd, &mhnsw_hliton));
       trx; trx= trx->next)
    trx->reset(nullptr);
  return 0;
}

int MHNSW_Trx::do_rollback(THD *thd, bool all)
{
  if (!all && thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
    return do_savepoint_rollback(thd, nullptr);

  MHNSW_Trx *trx_next;
  for (auto trx= static_cast<MHNSW_Trx*>(thd_get_ha_data(thd, &mhnsw_hliton));
       trx; trx= trx_next)
  {
    trx_next= trx->next;
    trx->~MHNSW_Trx();
  }
  thd_set_ha_data(current_thd, &mhnsw_hliton, nullptr);
  return 0;
}

int MHNSW_Trx::do_commit(THD *thd, bool all)
{
  if (!all && thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
    return 0;

  MHNSW_Trx *trx_next;
  for (auto trx= static_cast<MHNSW_Trx*>(thd_get_ha_data(thd, &mhnsw_hliton));
       trx; trx= trx_next)
  {
    trx_next= trx->next;
    if (trx->table_id)
    {
      const MDL_key *key= trx->table_id->get_key();
      LEX_CSTRING db=  {key->db_name(), key->db_name_length()},
                  tbl= {key->name(), key->name_length()};
      TABLE_LIST tl;
      tl.init_one_table(&db, &tbl, nullptr, TL_IGNORE);
      TABLE_SHARE *share= tdc_acquire_share(thd, &tl, GTS_TABLE, nullptr);
      if (share)
      {
        auto ctx= share->hls ? MHNSW_Share::get_from_share(share, nullptr)
                             : nullptr;
        if (ctx)
        {
          mysql_rwlock_wrlock(&ctx->commit_lock);
          ctx->version++;
          if (trx->list_of_nodes_is_lost)
            ctx->reset(share);
          else
          {
            // instead of invalidating, we could directly copy to MHNSW_Share
            // but MDEV-39832 says that it brings no benefits
            for (FVectorNode &from : trx->get_cache())
              if (FVectorNode *node= from.dirty ? ctx->find_node(from.gref()) : 0)
                node->vec= nullptr;
            ctx->start= nullptr;
          }
          ctx->release(true, share);
        }
        tdc_release_share(share);
      }
    }
    trx->~MHNSW_Trx();
  }
  thd_set_ha_data(current_thd, &mhnsw_hliton, nullptr);
  return 0;
}

int MHNSW_Trx::do_prepare(THD *thd, bool)
{
  /* Explicit XA is not supported yet */
  return thd->transaction->xid_state.is_explicit_XA()
         ? HA_ERR_UNSUPPORTED : 0;
}

MHNSW_Trx *MHNSW_Trx::get_from_thd(TABLE *table, bool for_update)
{
  if (!table->file->has_transactions())
      return NULL;

  THD *thd= table->in_use;
  auto trx= static_cast<MHNSW_Trx*>(thd_get_ha_data(thd, &mhnsw_hliton));
  if (!for_update && !trx)
    return NULL;

  while (trx && trx->table_id != table->mdl_ticket) trx= trx->next;
  if (!trx)
  {
    trx= new (&thd->transaction->mem_root) MHNSW_Trx(table);
    trx->next= static_cast<MHNSW_Trx*>(thd_get_ha_data(thd, &mhnsw_hliton));
    thd_set_ha_data(thd, &mhnsw_hliton, trx);
    if (!trx->next)
    {
      if (thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN))
        trans_register_ha(thd, true, &mhnsw_hliton, 0);
      trans_register_ha(thd, false, &mhnsw_hliton, 0);
    }
  }
  trx->refcnt++;
  return trx;
}

MHNSW_Share *MHNSW_Share::get_from_share(TABLE_SHARE *share, TABLE *table)
{
  share->lock_share();
  auto hlis= static_cast<mhnsw_share*>(share->hls);
  auto ctx= hlis->ctx;
  if (!ctx && table)
  {
    ctx= new (&hlis->s->mem_root) MHNSW_Share(table);
    if (!ctx) return nullptr;
    hlis->ctx= ctx;
    ctx->refcnt++;
  }
  if (ctx)
    ctx->refcnt++;
  share->unlock_share();
  return ctx;
}

int MHNSW_Share::acquire(MHNSW_Share **ctx, TABLE *table, bool for_update)
{
  TABLE *graph= table->hli->table;

  if (!(*ctx= MHNSW_Trx::get_from_thd(table, for_update)))
  {
    *ctx= MHNSW_Share::get_from_share(table->s, table);
    if (table->file->has_transactions())
      mysql_rwlock_rdlock(&(*ctx)->commit_lock);
  }

  if ((*ctx)->start)
    return 0;

  if (int err= graph->file->ha_index_init(IDX_LAYER, 1))
    return err;

  int err= graph->file->ha_index_last(graph->record[0]);
  graph->file->ha_index_end();
  if (err)
    return err;

  graph->file->position(graph->record[0]);
  (*ctx)->set_lengths(FVector::data_to_value_size(graph->field[FIELD_VEC]->value_length()));

  auto node= (*ctx)->get_node(graph->file->ref);
  if ((err= node->load_from_record(graph)))
    return err;

  (*ctx)->start= node; // set the shared start only when node is fully loaded
  return 0;
}

const FVector *FVector::create(const MHNSW_Share *ctx, void *mem, const void *src)
{
  float scale=0, *v= (float *)src;
  for (size_t i= 0; i < ctx->vec_len; i++)
    scale= std::max(scale, std::abs(get_float(v + i)));

  FVector *vec= align_ptr(mem);
  vec->scale= scale ? scale/32767 : 1;
  if (std::round(scale/vec->scale) > 32767)
    vec->scale= std::nextafter(vec->scale, FLT_MAX);
  for (size_t i= 0; i < ctx->vec_len; i++)
    vec->dims[i] = static_cast<int16_t>(std::round(get_float(v + i) / vec->scale));
  vec->postprocess(ctx->use_subdist, ctx->vec_len);
  if (ctx->metric == COSINE)
  {
    if (vec->abs2 > 0.0f)
    {
      vec->scale/= std::sqrt(2*vec->abs2);
      vec->subabs2/= 2*vec->abs2;
    }
    vec->abs2= 0.5f;
  }
  return vec;
}

/* copy the vector, preprocessed as needed */
const FVector *FVectorNode::make_vec(const void *v)
{
  return FVector::create(ctx, tref() + tref_len(), v);
}

FVectorNode::FVectorNode(MHNSW_Share *ctx_, const void *gref_)
  : ctx(ctx_), stored(true), deleted(false), dirty(false)
{
  memcpy(gref(), gref_, gref_len());
}

FVectorNode::FVectorNode(MHNSW_Share *ctx_, const void *tref_, uint8_t layer,
                         const void *vec_)
  : ctx(ctx_), stored(false), deleted(false), dirty(false)
{
  DBUG_ASSERT(tref_);
  memset(gref(), 0xff, gref_len()); // important: larger than any real gref
  memcpy(tref(), tref_, tref_len());
  vec= make_vec(vec_);

  alloc_neighborhood(layer);
}

inline float FVectorNode::distance_to(const FVector *other) const
{
  return vec->distance_to(other, ctx->vec_len);
}

inline float FVectorNode::distance_greater_than(const FVector *other,
                                                float than, dgt_mode mode,
                                                Stats *stats) const
{
  static constexpr float mul[3]= {0, 10, subdist_margin };
  if (mode == NOSTAT_NOSUBDIST)
    return distance_to(other);
  return vec->distance_greater_than(other, ctx->vec_len,
                                    than*mul[mode], stats);
}

int FVectorNode::alloc_neighborhood(uint8_t layer)
{
  if (neighbors)
    return 0;
  max_layer= layer;
  neighbors= (Neighborhood*)ctx->alloc_neighborhood(layer);
  auto ptr= (FVectorNode**)(neighbors + (layer+1));
  for (size_t i= 0; i <= layer; i++)
    ptr= neighbors[i].init(ptr, ctx->max_neighbors(i));
  return 0;
}

inline int FVectorNode::load(TABLE *graph)
{
  if (likely(vec))
    return 0;

  DBUG_ASSERT(stored);
  // trx: consider loading nodes from shared, when it makes sense
  // for ann_benchmarks it does not
  if (int err= graph->file->ha_rnd_pos(graph->record[0], gref()))
    return err;
  return load_from_record(graph);
}

int FVectorNode::load_from_record(TABLE *graph)
{
  DBUG_ASSERT(ctx->byte_len);

  uint ticket= ctx->lock_node(this);
  SCOPE_EXIT([this, ticket](){ ctx->unlock_node(ticket); });

  if (vec)
    return 0;

  String buf, *v= graph->field[FIELD_TREF]->val_str(&buf);
  deleted= graph->field[FIELD_TREF]->is_null();
  if (!deleted)
  {
    if (unlikely(v->length() != tref_len()))
      return my_errno= HA_ERR_CRASHED;
    memcpy(tref(), v->ptr(), v->length());
  }

  v= graph->field[FIELD_VEC]->val_str(&buf);
  if (unlikely(!v))
    return my_errno= HA_ERR_CRASHED;

  if (v->length() != FVector::data_size(ctx->vec_len))
    return my_errno= HA_ERR_CRASHED;
  FVector *vec_ptr= FVector::align_ptr(tref() + tref_len());
  memcpy(vec_ptr->data(), v->ptr(), v->length());
  vec_ptr->postprocess(ctx->use_subdist, ctx->vec_len);
  if (ctx->metric == COSINE)
    vec_ptr->abs2= 0.5f;

  longlong layer= graph->field[FIELD_LAYER]->val_int();
  if (layer > 100) // 10e30 nodes at M=2, more at larger M's
    return my_errno= HA_ERR_CRASHED;

  if (int err= alloc_neighborhood(static_cast<uint8_t>(layer)))
    return err;

  v= graph->field[FIELD_NEIGHBORS]->val_str(&buf);
  if (unlikely(!v))
    return my_errno= HA_ERR_CRASHED;

  // <N> <gref> <gref> ... <N> ...etc...
  uchar *ptr= (uchar*)v->ptr(), *end= ptr + v->length();
  for (size_t i=0; i <= max_layer; i++)
  {
    if (unlikely(ptr >= end))
      return my_errno= HA_ERR_CRASHED;
    size_t grefs= *ptr++;
    if (unlikely(grefs > ctx->max_neighbors(i)
                 || ptr + grefs * gref_len() > end))
      return my_errno= HA_ERR_CRASHED;
    neighbors[i].num= grefs;
    for (size_t j=0; j < grefs; j++, ptr+= gref_len())
      neighbors[i].links[j]= ctx->get_node(ptr);
  }
  vec= vec_ptr; // must be done at the very end
  return 0;
}

inline void FVectorNode::push_neighbor(size_t layer, FVectorNode *other)
{
  DBUG_ASSERT(neighbors[layer].num < ctx->max_neighbors(layer));
  size_t cur_num= neighbors[layer].num;
  if (ctx->bulk_active) // XXX remove if() always use bulk_links?
    neighbors[layer].bulk_links[cur_num].store(other);
  else
    neighbors[layer].links[cur_num]= other;
  neighbors[layer].num= cur_num + 1;
}

inline size_t FVectorNode::tref_len() const { return ctx->tref_len; }
inline size_t FVectorNode::gref_len() const { return ctx->gref_len; }
inline uchar *FVectorNode::gref() const { return (uchar*)(this+1); }
inline uchar *FVectorNode::tref() const { return gref() + gref_len(); }

const uchar *FVectorNode::get_key(const void *elem, size_t *key_len, my_bool)
{
  *key_len= static_cast<const FVectorNode*>(elem)->gref_len();
  return static_cast<const FVectorNode*>(elem)->gref();
}


/* common set of params for many search/select functions */
struct MHNSW_param
{
  MHNSW_Share *ctx;
  TABLE *graph;
  int layer;
  Stats acc;
  dgt_mode mode;
  MEM_ROOT *mem_root;
  MHNSW_param(MHNSW_Share *ctx, TABLE *graph, int layer, MEM_ROOT *mem_root_arg)
    : ctx(ctx), graph(graph), layer(layer), mem_root(mem_root_arg)
  {
    Stats stats;
    mode= ctx->read_stats(&stats);
    acc.diameter= stats.diameter;
  }
};

/* one visited node during the search. caches the distance to target */
struct Visited : public Sql_alloc
{
  FVectorNode *node;
  const float distance_to_target;
  Visited(FVectorNode *n, float d) : node(n), distance_to_target(d) {}
  static int cmp(void *, const void* a_, const void *b_)
  {
    const Visited *a= static_cast<const Visited*>(a_);
    const Visited *b= static_cast<const Visited*>(b_);
    return a->distance_to_target < b->distance_to_target ? -1 :
           a->distance_to_target > b->distance_to_target ?  1 : 0;
  }
};

/*
  nodes already seen during the search

  Open addressing with linear probing, nullptr marks an empty slot.
  Insert only, reserve() keeps the load factor at or below 1/2, so
  insert() always finds an empty slot.
  Tables are allocated on a MEM_ROOT, when the set grows the old table
  stays there until the MEM_ROOT is freed.
*/
class Visited_set
{
  MEM_ROOT *root;
  const FVectorNode **slots= nullptr;
  size_t capacity= 0, count= 0;
  uint shift;

  /* fibonacci hashing, the high bits of the product are the best mixed */
  size_t home(const FVectorNode *n) const
  { return (size_t)(((ulonglong)(intptr)n * 0x9E3779B97F4A7C15ULL) >> shift); }

public:
  Visited_set(MEM_ROOT *root) : root(root) {}

  /* make room for n more nodes, returns true on out-of-memory */
  bool reserve(size_t n)
  {
    size_t need= (count + n) * 2, new_capacity= capacity ? capacity : 16;
    if (need <= capacity)
      return false;
    while (new_capacity < need)
      new_capacity*= 2;

    const FVectorNode **old_slots= slots;
    const size_t old_capacity= capacity;
    if (!(slots= (const FVectorNode **)alloc_root(root,
                                      new_capacity * sizeof(*slots))))
      return true;
    bzero(slots, new_capacity * sizeof(*slots));
    capacity= new_capacity;
    shift= 64 - my_bit_log2_uint64(capacity);
    count= 0;
    for (size_t i= 0; i < old_capacity; i++)
      if (old_slots[i])
        insert(old_slots[i]);
    return false;
  }

  /* returns true if the node was not in the set */
  bool insert(const FVectorNode *n)
  {
    DBUG_ASSERT(n);
    DBUG_ASSERT(count < capacity / 2);
    for (size_t i= home(n);; i= (i + 1) & (capacity - 1))
    {
      if (slots[i] == n)
        return false;
      if (!slots[i])
      {
        slots[i]= n;
        count++;
        return true;
      }
    }
  }
};


/*
  selects best neighbors from the list of candidates plus one extra candidate

  one extra candidate is specified separately to avoid appending it to
  the Neighborhood candidates, which might be already at its max size.
*/
static int select_neighbors(MHNSW_param *p, FVectorNode *target,
                            const Neighborhood &candidates,
                            FVectorNode *extra_candidate,
                            size_t max_neighbor_connections)
{
  Queue<Visited> pq; // working queue

  if (pq.init(max_ef, false, Visited::cmp))
    return my_errno= HA_ERR_OUT_OF_MEM;

  MEM_ROOT * const root= p->mem_root;
  auto discarded= (Visited**)my_safe_alloca(sizeof(Visited**)*max_neighbor_connections);
  size_t discarded_num= 0;
  Neighborhood &neighbors= target->neighbors[p->layer];

  for (size_t i=0; i < candidates.num; i++)
  {
    FVectorNode *node= candidates.links[i];
    if (int err= node->load(p->graph))
      return err;
    pq.push(new (root) Visited(node, node->distance_to(target->vec)));
  }
  if (extra_candidate)
    pq.push(new (root) Visited(extra_candidate, extra_candidate->distance_to(target->vec)));

  DBUG_ASSERT(pq.elements());
  neighbors.num= 0;

  /*
    In bulk mode other threads read the links concurrently, the new list is
    collected separately and stored atomically. Otherwise it is built in
    place (exclusive access via TL_WRITE or MHNSW_Trx), all candidates are in
    pq already.
  */
  const bool bulk= p->ctx->bulk_active;
  FVectorNode **links= bulk
    ? (FVectorNode**)my_safe_alloca(sizeof(FVectorNode*) * max_neighbor_connections)
    : neighbors.links;

  while (pq.elements() && neighbors.num < max_neighbor_connections)
  {
    Visited *vec= pq.pop();
    FVectorNode * const node= vec->node;
    const float target_dista= std::max(32*FLT_EPSILON, vec->distance_to_target);
    bool discard= false;
    for (size_t i=0; i < neighbors.num; i++)
      if ((discard= node->distance_greater_than(links[i]->vec,
                            target_dista, p->mode, &p->acc) < target_dista))
        break;
    if (!discard)
      links[neighbors.num++]= node;
    else if (discarded_num + neighbors.num < max_neighbor_connections)
      discarded[discarded_num++]= vec;
  }

  for (size_t i=0; i < discarded_num && neighbors.num < max_neighbor_connections; i++)
    links[neighbors.num++]= discarded[i]->node;

  if (bulk) // copy back
  {
    for (size_t i= 0; i < neighbors.num; i++)
      neighbors.bulk_links[i].store(links[i]);
    my_safe_afree(links, sizeof(FVectorNode*) * max_neighbor_connections);
  }

  my_safe_afree(discarded, sizeof(Visited**)*max_neighbor_connections);
  return 0;
}


int FVectorNode::save(TABLE *graph)
{
  DBUG_ASSERT(vec);
  DBUG_ASSERT(neighbors);

  // MHNSW_Trx::do_commit() uses this flag to only invalidate the
  // MHNSW_Share copies that are now actually stale.
  // Mark as dirty BEFORE touching disk so a partially-written node still
  // forces share to reload.
  dirty= true;

  restore_record(graph, s->default_values);
  graph->field[FIELD_LAYER]->store(max_layer, false);
  if (deleted)
    graph->field[FIELD_TREF]->set_null();
  else
  {
    graph->field[FIELD_TREF]->set_notnull();
    graph->field[FIELD_TREF]->store_binary(tref(), tref_len());
  }
  graph->field[FIELD_VEC]->store_binary(vec->data(), FVector::data_size(ctx->vec_len));

  size_t total_size= 0;
  for (size_t i=0; i <= max_layer; i++)
    total_size+= 1 + gref_len() * neighbors[i].num;

  uchar *neighbor_blob= static_cast<uchar *>(my_safe_alloca(total_size));
  uchar *ptr= neighbor_blob;
  for (size_t i= 0; i <= max_layer; i++)
  {
    *ptr++= (uchar)(neighbors[i].num);
    for (size_t j= 0; j < neighbors[i].num; j++, ptr+= gref_len())
      memcpy(ptr, neighbors[i].links[j]->gref(), gref_len());
  }
  graph->field[FIELD_NEIGHBORS]->store_binary(neighbor_blob, total_size);

  int err;
  if (stored)
  {
    if (!(err= graph->file->ha_rnd_pos(graph->record[1], gref())))
    {
      err= graph->file->ha_update_row(graph->record[1], graph->record[0]);
      if (err == HA_ERR_RECORD_IS_THE_SAME)
        err= 0;
    }
  }
  else
  {
    err= graph->file->ha_write_row(graph->record[0]);
    graph->file->position(graph->record[0]);
    memcpy(gref(), graph->file->ref, gref_len());
    stored= true;
    ctx->cache_node(this);
  }
  my_safe_afree(neighbor_blob, total_size);
  return err;
}

static int update_second_degree_neighbors(MHNSW_param *p, FVectorNode *node)
{
  const uint max_neighbors= p->ctx->max_neighbors(p->layer);
  const bool bulk= p->ctx->bulk_active;
  Neighborhood &neighbors= node->neighbors[p->layer];
  p->ctx->assert_node_unlocked(node);

  /*
    In bulk mode other threads may change this unlocked neighborhood while
    it is being read, so the links are copied into a stable worklist.
    Otherwise the neighborhood itself is the worklist, it is not changed here.
  */
  size_t num_neighbors;
  FVectorNode **q= bulk
    ? (FVectorNode**) my_safe_alloca(sizeof(FVectorNode*) * max_neighbors)
    : neighbors.links;
  SCOPE_EXIT([q, bulk, max_neighbors]() {
    if (bulk)
      my_safe_afree(q, sizeof(*q) * max_neighbors);
  });

  if (bulk) // make a copy
  {
    for (num_neighbors= 0; num_neighbors < max_neighbors; num_neighbors++)
      if (!(q[num_neighbors]= neighbors.bulk_links[num_neighbors].load()))
        break;
  }
  else
    num_neighbors= neighbors.num;

  size_t head= 0;
  size_t tail= 0;
  size_t q_len= num_neighbors;

  while (q_len > 0)
  {
    FVectorNode *neigh= q[head];
    if (++head == num_neighbors)
      head= 0;
    q_len--;

    uint ticket= 0;
    if (bulk)
    {
      // Benchmarking showed 37% of workers time waiting on this lock,
      // hurting scalability, so defer contended nodes instead of blocking.
      // Totally skipping nodes without pushing them back in the queue made
      // the graph slightly worse, with no noticeable reduction in build time.
      //
      // XXX with bulk_lock_slots_per_worker perhaps trylock is not needed
      if (q_len == 0)
        ticket= p->ctx->lock_node(neigh);
      else if (!p->ctx->try_lock_node(neigh, ticket))
      {
        q[tail]= neigh;
        if (++tail == num_neighbors)
          tail= 0;
        q_len++;
        continue;
      }
    }

    Neighborhood &neighneighbors= neigh->neighbors[p->layer];
    FVectorNode **end= neighneighbors.links + neighneighbors.num;
    int err= 0;
    /* in bulk mode q can have neigh twice, if it was copied during a change */
    if (!bulk || std::find(neighneighbors.links, end, node) == end)
    {
      if (neighneighbors.num < max_neighbors)
        neigh->push_neighbor(p->layer, node);
      else
        err= select_neighbors(p, neigh, neighneighbors, node, max_neighbors);
    }

    if (bulk)
      p->ctx->unlock_node(ticket);
    else if (!err)
      err= neigh->save(p->graph);

    if (err)
      return err;
  }

  return 0;
}

static inline float lenient_furthest(const Queue<Visited> &q, float maxd, float l)
{
  float d0=maxd*l/2;
  float d= q.top()->distance_to_target;
  float k= 5;
  float x= (d-d0)/d0;
  float sigmoid= k*x/std::sqrt(1+(k*k-1)*x*x); // or any other sigmoid
  return d*(1 + (l - 1)/2 * (1 - sigmoid));
}

/*
  search with ef=1: move to the closest neighbor while it is closer than
  the current node.

  The distance to target strictly decreases, the walk never returns to
  a node it has left, so there is no visited set.

  @param[in/out] inout    in: the start node, out: the result node
*/
static int greedy_search_layer(MHNSW_param *p, const FVector *target,
                               Neighborhood *inout)
{
  DBUG_ASSERT(inout->num == 1);

  const bool bulk= p->ctx->bulk_active;
  FVectorNode *cur= inout->links[0];
  float cur_distance= cur->distance_to(target);
  p->acc.diameter= std::max(p->acc.diameter, cur_distance);

  for (FVectorNode *prev= nullptr; prev != cur; )
  {
    prev= cur;
    const Neighborhood &neighbors= prev->neighbors[p->layer];
    const size_t max_num= bulk ? p->ctx->max_neighbors(p->layer)
                               : neighbors.num;
    for (size_t i= 0; i < max_num; i++)
    {
      FVectorNode *link;
      if (bulk)
      {
        // loaded with acquire, see BulkLink, the list ends at the first nullptr
        if (!(link= neighbors.bulk_links[i].load()))
          break;
      }
      else
        link= neighbors.links[i];
      if (int err= link->load(p->graph))
        return err;
      float d= link->distance_greater_than(target, cur_distance, p->mode,
                                           &p->acc);
      if (d < cur_distance)
      {
        cur= link;
        cur_distance= d;
      }
    }
  }

  inout->links[0]= cur;
  return 0;
}


/*
  @param[in/out] inout    in: start nodes, out: result nodes
*/
static int search_layer(MHNSW_param *p, const FVector *target, float threshold,
                        uint result_size, Neighborhood *inout, bool construction)
{
  DBUG_ASSERT(inout->num > 0);
  DBUG_ASSERT(result_size > 1 || p->layer == 0); // or greedy_search_layer()

  MEM_ROOT * const root= p->mem_root;
  Queue<Visited> candidates, best;
  bool skip_deleted;
  uint ef= result_size;

  if (construction)
  {
    skip_deleted= false;
    ef= std::max(ef_construction, ef);
  }
  else
  {
    skip_deleted= p->layer == 0;
    ef= std::max(THDVAR(p->graph->in_use, ef_search), ef);
  }

  Visited_set visited(root);
  if (visited.reserve(ef))
    return my_errno= HA_ERR_OUT_OF_MEM;
  FVectorNode **unseen= (FVectorNode**)alloc_root(root,
                        sizeof(FVectorNode*) * p->ctx->max_neighbors(p->layer));
  if (!unseen)
    return my_errno= HA_ERR_OUT_OF_MEM;

  candidates.init(max_ef, false, Visited::cmp);
  best.init(ef, true, Visited::cmp);

  DBUG_ASSERT(inout->num <= result_size);
  for (size_t i=0; i < inout->num; i++)
  {
    auto node= inout->links[i];
    visited.insert(node);
    Visited *v= new (root) Visited(node, node->distance_to(target));
    p->acc.diameter= std::max(p->acc.diameter, v->distance_to_target);
    candidates.push(v);
    if ((skip_deleted && v->node->deleted) || threshold > NEAREST)
      continue;
    best.push(v);
  }

  float furthest_best= best.is_empty() ? FLT_MAX
                       : lenient_furthest(best, p->acc.diameter, leniency);
  const bool bulk= p->ctx->bulk_active;

  while (candidates.elements())
  {
    const Visited &cur= *candidates.pop();
    if (cur.distance_to_target > furthest_best && best.is_full())
      break; // All possible candidates are worse than what we have

    /*
      A node and its vector share one allocation. Prefetch unseen nodes before
      computing distances so later loads can overlap with work on earlier ones.
    */
    const Neighborhood &neighbors= cur.node->neighbors[p->layer];
    const size_t max_num= bulk ? p->ctx->max_neighbors(p->layer)
                               : neighbors.num;
    if (visited.reserve(max_num))
      return my_errno= HA_ERR_OUT_OF_MEM;
    size_t unseen_num= 0;
    for (size_t i= 0; i < max_num; i++)
    {
      FVectorNode *link;
      if (bulk)
      {
        // loaded with acquire, see BulkLink, the list ends at the first nullptr
        if (!(link= neighbors.bulk_links[i].load()))
          break;
      }
      else
        link= neighbors.links[i];
      if (!visited.insert(link))
        continue;
      my_prefetch(link);
      my_prefetch(reinterpret_cast<const char*>(link)
                  + CPU_LEVEL1_DCACHE_LINESIZE);
      unseen[unseen_num++]= link;
    }

    for (size_t i= 0; i < unseen_num; i++)
    {
      FVectorNode *link= unseen[i];
      if (int err= link->load(p->graph))
        return err;
      if (!best.is_full())
      {
        float distance= link->distance_to(target);
        if (distance <= threshold)
          continue;
        p->acc.diameter= std::max(p->acc.diameter, distance);
        Visited *v= new (root) Visited(link, distance);
        candidates.safe_push(v);
        if (skip_deleted && v->node->deleted)
          continue;
        best.push(v);
        furthest_best= lenient_furthest(best, p->acc.diameter, leniency);
      }
      else
      {
        float distance= link->distance_greater_than(target, furthest_best,
                                                    p->mode, &p->acc);
        if (distance <= threshold || distance >= furthest_best)
          continue;
        Visited *v= new (root) Visited(link, distance);
        candidates.safe_push(v);
        if (skip_deleted && v->node->deleted)
          continue;
        if (distance < best.top()->distance_to_target)
        {
          best.replace_top(v);
          furthest_best= lenient_furthest(best, p->acc.diameter, leniency);
        }
      }
    }
  }

  while (best.elements() > result_size)
    best.pop();

  inout->num= best.elements();
  for (FVectorNode **links= inout->links + inout->num; best.elements();)
    *--links= best.pop()->node;

  return 0;
}


static int insert_one_node(MHNSW_Share *ctx, TABLE *graph, MEM_ROOT *root,
                           FVectorNode *target)
{
  const size_t max_found= ctx->max_neighbors(0);
  const uint8_t max_layer= ctx->start->max_layer;
  uint8_t target_layer= target->max_layer;
  MHNSW_param p(ctx, graph, max_layer, root);
  p.acc.graph_size= 1; // we're adding one node to the graph
  DBUG_ASSERT(!graph == ctx->bulk_active);

  Neighborhood candidates;
  candidates.init((FVectorNode**)alloc_root(root,
                  sizeof(FVectorNode*) * max_found), max_found);
  candidates.links[candidates.num++]= ctx->start;

  for (; p.layer > target_layer; p.layer--)
  {
    if (int err= greedy_search_layer(&p, target->vec, &candidates))
      return err;
  }

  for (; p.layer >= 0; p.layer--)
  {
    uint max_neighbors= ctx->max_neighbors(p.layer);
    if (int err= search_layer(&p, target->vec, NEAREST, max_neighbors,
                              &candidates, true))
      return err;

    if (int err= select_neighbors(&p, target, candidates, 0, max_neighbors))
      return err;
  }

  ctx->add_to_stats(p.acc);

  if (graph)
  {
    if (int err= target->save(graph))
      return err;

    if (target_layer > max_layer)
      ctx->start= target;
  }

  for (p.layer= target_layer; p.layer >= 0; p.layer--)
  {
    if (int err= update_second_degree_neighbors(&p, target))
      return err;
  }
  return 0;
}


static uint8_t random_layer(MHNSW_Share *ctx, THD *thd, uint8_t max_layer)
{
  const double NORMALIZATION_FACTOR= 1 / std::log(ctx->M);
  double log= -std::log(my_rnd(&thd->rand)) * NORMALIZATION_FACTOR;
  return static_cast<uint8_t>(std::min(std::floor(log), max_layer + 1.0));
}

int mhnsw_index::insert_row(TABLE *tbl, KEY *keyinfo)
{
  //Check if bulk insert is active
  if (bulk)
    return bulk_insert_row(tbl, keyinfo);

  THD *thd= tbl->in_use;
  MY_BITMAP *old_map= dbug_tmp_use_all_columns(tbl, &tbl->read_set);
  Field *vec_field= keyinfo->key_part->field;
  String buf, *res= vec_field->val_str(&buf);
  MHNSW_Share *ctx;

  /* metadata are checked on open */
  DBUG_ASSERT(keyinfo->algorithm == HA_KEY_ALG_VECTOR);
  DBUG_ASSERT(keyinfo->usable_key_parts == 1);
  DBUG_ASSERT(vec_field->binary());
  DBUG_ASSERT(vec_field->cmp_type() == STRING_RESULT);
  DBUG_ASSERT(res); // ER_INDEX_CANNOT_HAVE_NULL
  DBUG_ASSERT(tbl->file->ref_length <= table->field[FIELD_TREF]->field_length);
  DBUG_ASSERT(res->length() > 0);
  DBUG_ASSERT(res->length() % 4 == 0);

  tbl->file->position(tbl->record[0]);

  int err= MHNSW_Share::acquire(&ctx, tbl, true);
  SCOPE_EXIT([ctx, tbl](){ ctx->release(tbl); });
  if (err)
  {
    if (err != HA_ERR_END_OF_FILE)
      return err;

    // First insert!
    ctx->set_lengths(res->length());
    FVectorNode *target= new (ctx->alloc_node())
                   FVectorNode(ctx, tbl->file->ref, 0, res->ptr());
    if (!((err= target->save(table))))
      ctx->start= target;
    return err;
  }

  if (ctx->byte_len != res->length())
    return my_errno= HA_ERR_CRASHED;

  MEM_ROOT_SAVEPOINT memroot_sv;
  root_make_savepoint(thd->mem_root, &memroot_sv);
  SCOPE_EXIT([memroot_sv](){ root_free_to_savepoint(&memroot_sv); });

  uint8_t target_layer= random_layer(ctx, thd, ctx->start->max_layer);

  FVectorNode *target= new (ctx->alloc_node())
                 FVectorNode(ctx, tbl->file->ref, target_layer, res->ptr());

  if ((err= table->file->ha_rnd_init(0)))
    return err;

  err= insert_one_node(ctx, table, table->in_use->mem_root, target);

  dbug_tmp_restore_column_map(&tbl->read_set, old_map);
  table->file->ha_rnd_end();
  return err;
}


/* "top" layers have fewer than bulk_min_nodes_per_layer_per_worker nodes */
enum { BULK_TOP= false, BULK_BOTTOM= true };

struct MHNSW_Bulk_context : public Sql_alloc
{
  MHNSW_Share *ctx;
  THD *thd;
  /*
    nodes[BULK_TOP] are inserted sequentially and include the start node,
    nodes[BULK_BOTTOM] are inserted in parallel
  */
  DYNAMIC_ARRAY nodes[2];
  uint8_t top_layer;       // nodes on this layer and above go to BULK_TOP
  uint8_t max_layer;
  ha_rows rows;            // estimated number of rows to insert
  size_t running;          // running workers, protected by workers_lock
  mysql_mutex_t workers_lock;
  mysql_cond_t workers_done;
};

struct BulkThreadArg
{
  MHNSW_Bulk_context *bulk;
  size_t from, to; // [from, to) range of nodes for this worker
  int error;
};


/*
  Inserts nodes [from, to) into the graph, in this order.
  Stops early if the statement is killed.
*/
static int bulk_insert_nodes(MHNSW_Bulk_context *bulk, FVectorNode **from,
                             FVectorNode **to)
{
  int err= 0;
  MEM_ROOT root;
  init_alloc_root(PSI_INSTRUMENT_MEM, &root, 256*1024, 0, MYF(0));

  for (FVectorNode **cur= from; cur < to && !bulk->thd->killed; cur++)
  {
    FVectorNode *target= *cur;

    if ((err= insert_one_node(bulk->ctx, nullptr, &root, target)))
      break;

    free_root(&root, MYF(MY_MARK_BLOCKS_FREE));
  }

  free_root(&root, MYF(0));
  return err;
}


static void *bulk_worker(void *param)
{
  my_thread_init();

  BulkThreadArg *arg= (BulkThreadArg*) param;
  MHNSW_Bulk_context *bulk= arg->bulk;
  FVectorNode **bottom= (FVectorNode**) bulk->nodes[BULK_BOTTOM].buffer;
  FVectorNode **chunk_start= bottom + arg->from;
  FVectorNode **chunk_end= bottom + arg->to;

  if (DBUG_IF("mhnsw_bulk_worker_error") && arg->from == 0)
    arg->error= HA_ERR_OUT_OF_MEM;
  else
    arg->error= bulk_insert_nodes(bulk, chunk_start, chunk_end);

  /* stop other workers, the first error is reported, not KILL */
  if (arg->error)
    bulk->thd->set_killed(KILL_BAD_DATA);

  mysql_mutex_lock(&bulk->workers_lock);
  if (!--bulk->running)
    mysql_cond_signal(&bulk->workers_done);
  mysql_mutex_unlock(&bulk->workers_lock);
  my_thread_end();
  return nullptr;
}

/*
  Prepares the bulk build: rows are collected and the graph is built in
  end_bulk_insert().

  @retval  0  bulk build started
  @retval -1  bulk build is not used, rows are inserted one by one
  @retval >0  error code
*/
int mhnsw_index::start_bulk_insert(TABLE *tbl, KEY *keyinfo, ha_rows rows)
{
  DBUG_ASSERT(!bulk);
  DBUG_ASSERT(!context);
  DBUG_ASSERT(keyinfo->algorithm == HA_KEY_ALG_VECTOR);
  DBUG_ASSERT(keyinfo->usable_key_parts == 1);

  MHNSW_Share *ctx= nullptr;
  int err= MHNSW_Share::acquire(&ctx, tbl, true);
  SCOPE_EXIT([&ctx, tbl](){ if (ctx) ctx->release(tbl); });
  if (err && err != HA_ERR_END_OF_FILE && err != HA_ERR_KEY_NOT_FOUND)
    return err;

  const uint workers= (uint) std::min<ha_rows>(my_getncpus(),
                                               rows / bulk_min_rows_per_worker);
  if (workers <= 1)
    return -1;

  push_warning_printf(tbl->in_use, Sql_condition::WARN_LEVEL_NOTE,
                      ER_UNKNOWN_ERROR, "MHNSW: bulk insert using %u threads",
                      workers);

  /*
    To reduce contention we insert top few layers sequentially.
    Top layers are layers with fewer than bulk_min_nodes_per_layer_per_worker
    nodes.
  */
  uint8_t top_layer= 0;
  double nodes= (double) rows / workers;
  for (; nodes >= bulk_min_nodes_per_layer_per_worker; nodes/= ctx->M)
    top_layer++;
  /* plus at most top_layer nodes that raise the max layer below top_layer */
  const ha_rows top_rows= (ha_rows) (nodes * workers) + top_layer;
  const ha_rows bottom_rows= rows - top_rows;

  MHNSW_Bulk_context *bulk= new (tbl->in_use->mem_root) MHNSW_Bulk_context();
  if (!bulk || DBUG_IF("mhnsw_bulk_begin_error"))
    return my_errno= HA_ERR_OUT_OF_MEM;

  /*
    Rough cache memory used per node: the node itself, its vector and
    layer 0 neighbors.
    The bulk build stops collecting nodes when the cache exceeds
    mhnsw_max_cache_size, so there is no need to reserve space for more
    nodes than fit there.
  */
  const size_t bytes_per_node= sizeof(FVectorNode) + ctx->gref_len
    + FVector::alloc_size(keyinfo->key_part->field->field_length / sizeof(float))
    + sizeof(Neighborhood) + ctx->tref_len
    + sizeof(FVectorNode*) * MY_ALIGN(ctx->M, 4) * 2;
  /*we add a 10% margin to avoid reallocations when rows is approximate (InnoDB)*/
  const ha_rows bottom_alloc= std::min<ha_rows>(bottom_rows + bottom_rows / 10,
                                     mhnsw_max_cache_size / bytes_per_node);
  if (my_init_dynamic_array(PSI_INSTRUMENT_MEM, &bulk->nodes[BULK_BOTTOM],
                            sizeof(FVectorNode*), bottom_alloc, bottom_alloc,
                            MYF(0)))
    return my_errno= HA_ERR_OUT_OF_MEM;
  if (my_init_dynamic_array(PSI_INSTRUMENT_MEM, &bulk->nodes[BULK_TOP],
                            sizeof(FVectorNode*), top_rows + top_rows / 10,
                            top_rows, MYF(0)))
  {
    delete_dynamic(&bulk->nodes[BULK_BOTTOM]);
    return my_errno= HA_ERR_OUT_OF_MEM;
  }

  bulk->rows= rows;
  bulk->top_layer= top_layer;
  bulk->ctx= ctx;
  bulk->thd= tbl->in_use;
  bulk->ctx->bulk_active= 1;
  DBUG_ASSERT(!bulk->ctx->start);
  bulk->max_layer= 0;
  this->bulk= bulk;
  ctx= nullptr;

  /*
    Two more progress stages: building the graph and saving it.
    The first progress report comes later, so the client sees the
    final number of stages from the start.

    XXX add an API for that
  */
  THD *thd= tbl->in_use;
  if (thd->progress.arena == thd->stmt_arena)
    thd->progress.max_stage+= 2;
  return 0;
}

int mhnsw_index::bulk_insert_row(TABLE *tbl, KEY *keyinfo)
{
  MHNSW_Share *ctx= bulk->ctx;
  MY_BITMAP *old_map= dbug_tmp_use_all_columns(tbl, &tbl->read_set);
  SCOPE_EXIT([tbl, old_map]() {
    dbug_tmp_restore_column_map(&tbl->read_set, old_map);
  });

  DBUG_ASSERT(bulk);
  DBUG_ASSERT(!context);
  DBUG_ASSERT(keyinfo->algorithm == HA_KEY_ALG_VECTOR);
  DBUG_ASSERT(keyinfo->usable_key_parts == 1);

  Field *vec_field= keyinfo->key_part->field;
  String buf, *res= vec_field->val_str(&buf);

  DBUG_ASSERT(vec_field->binary());
  DBUG_ASSERT(vec_field->cmp_type() == STRING_RESULT);
  DBUG_ASSERT(res); // ER_INDEX_CANNOT_HAVE_NULL
  DBUG_ASSERT(res->length() > 0);
  DBUG_ASSERT(res->length() % 4 == 0);
  DBUG_ASSERT(tbl->file->ref_length <= table->field[FIELD_TREF]->field_length);

  tbl->file->position(tbl->record[0]);

  if (ctx->byte_len == 0)
    ctx->set_lengths(res->length());

  if (ctx->byte_len != res->length())
    return my_errno= HA_ERR_CRASHED;

  uint8_t max_layer= bulk->max_layer;
  uint8_t target_layer= random_layer(ctx, tbl->in_use, max_layer);

  /*
    BULK_TOP must contain a node on the highest layer, to be the start node,
    even if no node reaches top_layer. If all nodes are on layer 0,
    end_bulk_insert() moves one of them to BULK_TOP.
  */
  const int part= target_layer < bulk->top_layer && target_layer <= max_layer;
  if (target_layer > max_layer)
    bulk->max_layer= target_layer;

  FVectorNode *node= new (ctx->alloc_node()) FVectorNode(ctx, tbl->file->ref,
                                                     target_layer, res->ptr());

  if (insert_dynamic(&bulk->nodes[part], &node))
    return HA_ERR_OUT_OF_MEM;

  ulonglong memory_usage= ctx->cache_size();
  if (memory_usage > mhnsw_max_cache_size)
  {
    push_warning_printf(tbl->in_use, Sql_condition::WARN_LEVEL_NOTE,
                        ER_OUT_OF_SORTMEMORY,
                        "MHNSW: bulk insert disabled because memory usage (%llu) "
                        "exceeds mhnsw_max_cache_size (%llu). Falling back to normal insert.",
                        memory_usage, mhnsw_max_cache_size);
    return end_bulk_insert(tbl, keyinfo, false);
  }
  return 0;
}

/*
  Writes all collected nodes into the graph table.

  The nodes are saved twice, pass is 0 or 1, both passes together are
  one progress stage. It ends at progress all_nodes out of rows, the rows
  collected so far. If the bulk build was cut short, the remaining rows are
  inserted one by one in this stage, and ALTER TABLE continues counting them
  from thd->progress.counter.
*/
static int bulk_save_nodes(MHNSW_Bulk_context *bulk, TABLE *graph, uint pass)
{
  const ulonglong all_nodes= bulk->nodes[BULK_TOP].elements +
                             bulk->nodes[BULK_BOTTOM].elements;
  const ulonglong max_progress= std::max<ulonglong>(all_nodes, bulk->rows);
  ulonglong saved= pass * all_nodes;
  for (DYNAMIC_ARRAY &arr : bulk->nodes)
    for (size_t i= 0; i < arr.elements; i++)
    {
      if (bulk->thd->killed)
        return my_errno= HA_ERR_ABORTED_BY_USER;
      FVectorNode *node= *dynamic_element(&arr, i, FVectorNode**);
      if (int err= node->save(graph))
        return err;
      if ((++saved & 1023) == 0)
        thd_progress_report(bulk->thd, saved / 2, max_progress);
    }
  return 0;
}


/*
  Builds the graph from the collected nodes and writes it into the graph table.
  With discard=true only frees the bulk context, the graph table is not written.
*/
int mhnsw_index::end_bulk_insert(TABLE *tbl, KEY *keyinfo, bool discard)
{
  DBUG_ASSERT(!context);
  THD *thd= tbl->in_use;
  TABLE *graph= table;
  if (!this->bulk)
    return 0;

  MHNSW_Bulk_context *bulk= this->bulk;

  DBUG_ASSERT(graph);
  DBUG_ASSERT(bulk);

  MHNSW_Share *ctx= bulk->ctx;
  SCOPE_EXIT([this, ctx, bulk, tbl](){
    for (DYNAMIC_ARRAY &arr : bulk->nodes)
      delete_dynamic(&arr);
    ctx->reset(tbl->s);
    ctx->bulk_active= 0;
    ctx->release(tbl);
    this->bulk= nullptr;
  });

  DYNAMIC_ARRAY &top_nodes= bulk->nodes[BULK_TOP];
  DYNAMIC_ARRAY &bottom_nodes= bulk->nodes[BULK_BOTTOM];
  const size_t all_nodes= top_nodes.elements + bottom_nodes.elements;
  if (discard || all_nodes == 0)
    return 0;

  thd_progress_next_stage(thd);
  /* Need to restore old proc_info in case bulk ends early because of OOM */
  const char *old_info= thd_proc_info(thd, "Building vector index");
  SCOPE_EXIT([thd, old_info]() { thd_proc_info(thd, old_info); });

  if (!top_nodes.elements) // all nodes are on layer 0
    insert_dynamic(&top_nodes, pop_dynamic(&bottom_nodes));

  FVectorNode **top= (FVectorNode**) top_nodes.buffer;
  FVectorNode **top_end= top + top_nodes.elements;
  ctx->start= top[0];

  uint workers= std::min(
    std::max<uint>((uint) (bottom_nodes.elements / bulk_min_rows_per_worker), 1),
    std::min<uint>(my_getncpus(), 2*ctx->M) // heuristic, best by test
  );

  pthread_t *threads= (pthread_t*)
    my_malloc(PSI_INSTRUMENT_MEM, sizeof(pthread_t) * workers, MYF(MY_WME));
  BulkThreadArg *args= (BulkThreadArg*)
    my_malloc(PSI_INSTRUMENT_MEM, sizeof(BulkThreadArg) * workers, MYF(MY_WME));
  SCOPE_EXIT([threads, args]() {
    my_free(threads);
    my_free(args);
  });
  if (!threads || !args)
    return my_errno= HA_ERR_OUT_OF_MEM;

  if (ctx->alloc_bulk_node_locks(workers * bulk_lock_slots_per_worker))
    return my_errno= HA_ERR_OUT_OF_MEM;
  SCOPE_EXIT([ctx]() { ctx->free_bulk_node_locks(); });

  if (int err= bulk_insert_nodes(bulk, top + 1, top_end))
    return err;

  size_t chunk_size = bottom_nodes.elements / workers;
  size_t remainder = bottom_nodes.elements % workers;
  size_t current_start = 0;
  size_t workers_spawned= 0;
  bulk->running= workers;
  mysql_mutex_init(PSI_INSTRUMENT_ME, &bulk->workers_lock, MY_MUTEX_INIT_FAST);
  mysql_cond_init(PSI_INSTRUMENT_ME, &bulk->workers_done, nullptr);
  SCOPE_EXIT([bulk]() {
    mysql_cond_destroy(&bulk->workers_done);
    mysql_mutex_destroy(&bulk->workers_lock);
  });

  for (size_t i= 0; i < workers; i++)
  {
    size_t count= chunk_size + (i < remainder);
    args[i].bulk= bulk;
    args[i].from = current_start;
    args[i].to = current_start + count;
    args[i].error= 0;
    current_start += count;

    if (mysql_thread_create(0, &threads[i], nullptr, bulk_worker, &args[i]))
    {
      thd->set_killed(KILL_BAD_DATA);
      for (size_t j= 0; j < workers_spawned; j++)
        pthread_join(threads[j], nullptr);
      return my_errno= HA_ERR_OUT_OF_MEM;
    }
    workers_spawned++;
  }

  DEBUG_SYNC(thd, "mhnsw_bulk_build");

  mysql_mutex_lock(&bulk->workers_lock);
  while (bulk->running)
  {
    uint seconds= MY_MAX(thd->variables.progress_report_time,
                         global_system_variables.progress_report_time);
    struct timespec abstime;
    set_timespec(abstime, seconds ? seconds : 1);
    mysql_cond_timedwait(&bulk->workers_done, &bulk->workers_lock, &abstime);
    Stats stats;
    ctx->read_stats(&stats);
    thd_progress_report(thd, stats.graph_size, all_nodes);
  }
  mysql_mutex_unlock(&bulk->workers_lock);

  int err= 0;
  for (size_t i= 0; i < workers_spawned; i++)
  {
    pthread_join(threads[i], nullptr);
    if (args[i].error && !err)
      err= args[i].error;
  }

  if (err)
    return err;
  if (thd->killed)
    return my_errno= HA_ERR_ABORTED_BY_USER;

  thd_progress_next_stage(thd);
  thd_proc_info(thd, "Saving vector index");

  graph->file->ha_start_bulk_insert(all_nodes, 0);
  bool bulk_base_started= true;
  SCOPE_EXIT([graph, &bulk_base_started](){
    if (bulk_base_started)
      graph->file->ha_end_bulk_insert();
  });

  // technically, this step can be avoided for InnoDB where grefs can be
  // guessed w/o write. but it only takes ~10 seconds per 1M rows.
  if (int err= bulk_save_nodes(bulk, graph, 0))
    return err;

  bulk_base_started= false;
  if (int err= graph->file->ha_end_bulk_insert())
    return err;

  if (int err= graph->file->ha_rnd_init(0))
    return err;
  SCOPE_EXIT([graph](){ graph->file->ha_rnd_end(); });

  return bulk_save_nodes(bulk, graph, 1);
}


struct Search_context: public Sql_alloc
{
  Neighborhood found;
  MHNSW_Share *ctx;
  const FVector *target;
  ulonglong ctx_version;
  size_t pos= 0;
  float threshold= NEAREST/2;
  Search_context(Neighborhood *n, MHNSW_Share *s, const FVector *v)
    : found(*n), ctx(s->dup(false)), target(v), ctx_version(ctx->version) {}
};


int mhnsw_index::read_first(TABLE *tbl, KEY *keyinfo, const uchar *value,
                            size_t value_len, ulonglong limit, bool ref_only)
{
  DBUG_ASSERT(!context);
  DBUG_ASSERT(!bulk);
  THD *thd= tbl->in_use;
  DBUG_ASSERT(!ref_only);

  limit= std::min<ulonglong>(limit, max_ef);

  String buf;
  MHNSW_Share *ctx;

  if (int err= tbl->file->ha_rnd_init(0))
    return err;

  int err= MHNSW_Share::acquire(&ctx, tbl, false);
  SCOPE_EXIT([ctx, tbl](){ ctx->release(tbl); });
  if (err)
    return err;

  Neighborhood candidates;
  candidates.init(thd->alloc<FVectorNode*>(limit), limit);

  // one could put all max_layer nodes in candidates
  // but it has no effect on the recall or speed
  candidates.links[candidates.num++]= ctx->start;

  /*
    if the query vector is NULL or invalid, VEC_DISTANCE will return
    NULL, so the result is basically unsorted, we can return rows
    in any order. Let's use some hardcoded value here
  */
  if (value_len != ctx->byte_len)
  {
    buf.alloc(ctx->byte_len);
    buf.length(ctx->byte_len);
    for (size_t i=0; i < ctx->vec_len; i++)
      ((float*)buf.ptr())[i]= i == 0;
    value= (const uchar *)buf.ptr();
  }

  auto target= FVector::create(ctx, thd->alloc(FVector::alloc_size(ctx->vec_len)),
                               value);

  if (int err= table->file->ha_rnd_init(0))
    return err;

  MHNSW_param p(ctx, table, candidates.links[0]->max_layer, table->in_use->mem_root);

  for (; p.layer > 0; p.layer--)
  {
    if (int err= greedy_search_layer(&p, target, &candidates))
    {
      table->file->ha_rnd_end();
      return err;
    }
  }

  if (int err= search_layer(&p, target, NEAREST, static_cast<uint>(limit),
                            &candidates, false))
  {
    table->file->ha_rnd_end();
    return err;
  }
  ctx->add_to_stats(p.acc);

  auto result= new (thd->mem_root) Search_context(&candidates, ctx, target);
  context= result;

  return read_next(tbl);
}

int mhnsw_index::read_next(TABLE *tbl)
{
  DBUG_ASSERT(context);
  DBUG_ASSERT(!bulk);

  auto result= context;

  if (result->pos < result->found.num)
  {
    uchar *ref= result->found.links[result->pos++]->tref();
    return tbl->file->ha_rnd_pos(tbl->record[0], ref);
  }
  if (!result->found.num)
    return my_errno= HA_ERR_END_OF_FILE;

  MHNSW_Share *ctx= result->ctx->dup(tbl->file->has_transactions());
  SCOPE_EXIT([&ctx, tbl](){ ctx->release(tbl); });

  if (ctx->version != result->ctx_version)
  {
    // oops, shared ctx was modified, need to switch to MHNSW_Trx
    MHNSW_Share *trx;
    table->file->ha_rnd_end();
    int err= MHNSW_Share::acquire(&trx, tbl, true);
    SCOPE_EXIT([&trx, tbl](){ trx->release(tbl); });
    if (int err2= table->file->ha_rnd_init(0))
      err= err ? err : err2;
    if (err)
      return err;
    for (size_t i=0; i < result->found.num; i++)
    {
      FVectorNode *node= trx->get_node(result->found.links[i]->gref());
      if (!node)
        return my_errno= HA_ERR_OUT_OF_MEM;
      if ((err= node->load(table)))
        return err;
      result->found.links[i]= node;
    }
    ctx->release(false, tbl->s);      // release shared ctx
    result->ctx= trx->dup(false);       // replace it with trx
    result->ctx_version= trx->version;
    std::swap(trx, ctx);        // free shared ctx in this scope, keep trx
  }

  float new_threshold= result->found.links[result->found.num-1]->distance_to(result->target);
  MHNSW_param p(ctx, table, 0, table->in_use->mem_root);
  if (int err= search_layer(&p, result->target, result->threshold,
                            static_cast<uint>(result->pos), &result->found, false))
    return err;
  result->pos= 0;
  result->threshold= new_threshold + FLT_EPSILON;
  return read_next(tbl);
}

int mhnsw_index::read_end(TABLE *tbl)
{
  DBUG_ASSERT(context);
  DBUG_ASSERT(!bulk);
  context->ctx->release(false, tbl->s);
  context= 0;
  table->file->ha_rnd_end();
  return 0;
}


int mhnsw_index::delete_row(TABLE *tbl, const uchar *rec, KEY *keyinfo)
{
  DBUG_ASSERT(!bulk);
  handler *h= tbl->file;
  MHNSW_Share *ctx;

  int err= MHNSW_Share::acquire(&ctx, tbl, true);
  SCOPE_EXIT([ctx, tbl](){ ctx->release(tbl); });
  if (err)
    return err;

  /* metadata are checked on open */
  DBUG_ASSERT(keyinfo->algorithm == HA_KEY_ALG_VECTOR);
  DBUG_ASSERT(keyinfo->usable_key_parts == 1);
  DBUG_ASSERT(h->ref_length <= table->field[FIELD_TREF]->field_length);

  // target record:
  h->position(rec);
  table->field[FIELD_TREF]->set_notnull();
  table->field[FIELD_TREF]->store_binary(h->ref, h->ref_length);

  uchar *key= (uchar*)alloca(table->key_info[IDX_TREF].key_length);
  key_copy(key, table->record[0], &table->key_info[IDX_TREF],
           table->key_info[IDX_TREF].key_length);

  if (int err= table->file->ha_index_read_idx_map(table->record[1], IDX_TREF,
                                        key, HA_WHOLE_KEY, HA_READ_KEY_EXACT))
   return err;

  restore_record(table, record[1]);
  table->field[FIELD_TREF]->set_null();
  if (int err= table->file->ha_update_row(table->record[1], table->record[0]))
    return err;

  table->file->position(table->record[0]);
  FVectorNode *node= ctx->get_node(table->file->ref);
  node->deleted= true;
  node->dirty= true;     // forces share-cache invalidation on commit

  return 0;
}

int mhnsw_index::delete_all(TABLE *tbl, KEY *keyinfo, bool truncate)
{
  DBUG_ASSERT(!bulk);
  DBUG_ASSERT(!context);
  /* metadata are checked on open */
  DBUG_ASSERT(keyinfo->algorithm == HA_KEY_ALG_VECTOR);
  DBUG_ASSERT(keyinfo->usable_key_parts == 1);

  if (int err= truncate ? table->file->truncate()
                        : table->file->delete_all_rows())
   return err;

  MHNSW_Share *ctx;
  if (!MHNSW_Share::acquire(&ctx, tbl, true))
    ctx->reset(tbl->s);

  ctx->release(tbl);
  return 0;
}

st_plugin_int *mhnsw_plugin;

static int mhnsw_init(void *p)
{
  mhnsw_plugin= (st_plugin_int *)p;
  mhnsw_plugin->data= &mhnsw_hliton;
  if (setup_transaction_participant(mhnsw_plugin))
    return 1;

  return resolve_sysvar_table_options(mhnsw_index_options);
}

static int mhnsw_deinit(void *)
{
  free_sysvar_table_options(mhnsw_index_options);
  return 0;
}

static struct st_mysql_storage_engine mhnsw_daemon=
{ MYSQL_DAEMON_INTERFACE_VERSION };

static struct st_mysql_sys_var *mhnsw_sys_vars[]=
{
  MYSQL_SYSVAR(max_cache_size),
  MYSQL_SYSVAR(default_m),
  MYSQL_SYSVAR(default_distance),
  MYSQL_SYSVAR(ef_search),
  NULL
};

//IS table

namespace Show {

static ST_FIELD_INFO vector_indexes_fields[] =
{
  Column("TABLE_CATALOG",     Varchar(64),   NOT_NULL),
  Column("TABLE_SCHEMA",      Varchar(64),   NOT_NULL),
  Column("TABLE_NAME",        Varchar(64),   NOT_NULL),
  Column("INDEX_NAME",        Varchar(64),   NOT_NULL),
  Column("VECTOR_DIMENSIONS", ULong(10),     NOT_NULL),
  Column("INDEX_SIZE",        ULonglong(19), NULLABLE, OPEN_FULL_TABLE),
  Column("TOTAL_NODES",       ULonglong(19), NOT_NULL, OPEN_FULL_TABLE),
  Column("CACHED_NODES",      ULonglong(19), NOT_NULL, OPEN_FULL_TABLE),
  Column("DELETED_ROWS",      ULonglong(19), NULLABLE, OPEN_FULL_TABLE),
  Column("SUBDIST_ENABLED",   Varchar(3),    NULLABLE, OPEN_FULL_TABLE),
  Column("MEMORY_SIZE",       ULonglong(19), NOT_NULL, OPEN_FULL_TABLE),
  CEnd()
};

} //end namespace

enum vector_indexes_fields_enum
{
  TABLE_CATALOG,
  TABLE_SCHEMA,
  TABLE_NAME,
  INDEX_NAME,
  VECTOR_DIMENSIONS,
  INDEX_SIZE,
  TOTAL_NODES,
  CACHED_NODES,
  DELETED_ROWS,
  SUBDIST_ENABLED,
  MEMORY_SIZE
};

static int get_schema_vector_indexes_record(THD *thd, TABLE_LIST *tables,
                       TABLE *out_table, bool res, const LEX_CSTRING *db_name,
                       const LEX_CSTRING *table_name)
{
  if (res)
    return 0;

  TABLE *base_table= tables->table;
  TABLE_SHARE *share= base_table->s;

  if (!share->hlindexes())
    return 0;

  /*
    base_table->file == NULL means the table wasn't opened in the engine,
    meaning none of the OPEN_FULL_TABLE fields were queried
  */
  if (!base_table->hli && base_table->file &&
      base_table->hlindex_open(base_table->s->keys))
    return 0;

  KEY *key= &share->key_info[share->keys];
  if (key->algorithm != HA_KEY_ALG_VECTOR)
    return 0;

  Field *fld= key->key_part[0].field;
  if (!get_schema_privileges_for_show(thd, tables, TABLE_ACLS, false) &&
      !(get_column_grant(thd, &tables->grant, db_name->str, table_name->str,
                         fld->field_name) & COL_ACLS))
    return 0;

  CHARSET_INFO *cs= system_charset_info;
  restore_record(out_table, s->default_values);

  // TABLE_CATALOG, TABLE_SCHEMA, TABLE_NAME, INDEX_NAME
  out_table->field[TABLE_CATALOG]->store(STRING_WITH_LEN("def"), cs);
  out_table->field[TABLE_SCHEMA]->store(db_name->str, db_name->length, cs);
  out_table->field[TABLE_NAME]->store(table_name->str, table_name->length, cs);
  out_table->field[INDEX_NAME]->store(key->name.str, key->name.length, cs);

  auto ctx= share->hls
            ? MHNSW_Share::get_from_share(share, nullptr)
            : nullptr;

  // VECTOR_DIMENSIONS
  uint dims= fld ? fld->field_length / sizeof(float) : 0;
  out_table->field[VECTOR_DIMENSIONS]->store(dims, true);

  // SUBDIST_ENABLED
  dgt_mode subdist_mode= NOSTAT_NOSUBDIST;
  if (ctx)
  {
    Stats stats;
    subdist_mode= ctx->read_stats(&stats);
  }
  else if (maybe_use_subdist(dims))
    subdist_mode= STAT_NOSUBDIST;

  if (subdist_mode == STAT_NOSUBDIST)
    out_table->field[SUBDIST_ENABLED]->set_null();
  else
  {
    out_table->field[SUBDIST_ENABLED]->set_notnull();
    out_table->field[SUBDIST_ENABLED]->store(Show::Yes_or_no::value(subdist_mode == STAT_SUBDIST), cs);
  }

  handler *graph_file= base_table->hli ? base_table->hli->table->file : nullptr;
  handler *base_file= base_table->file;

  ha_rows disk_nodes=0;
  if (graph_file && !graph_file->info(HA_STATUS_VARIABLE))
  {
    disk_nodes= graph_file->stats.records;
    // INDEX_SIZE
    out_table->field[INDEX_SIZE]->set_notnull();
    out_table->field[INDEX_SIZE]->store(graph_file->stats.data_file_length
                                 + graph_file->stats.index_file_length, true);

    // DELETED_ROWS
    if (base_file && !base_file->info(HA_STATUS_VARIABLE))
    {
      ha_rows base_records= base_file->stats.records;
      ha_rows deleted_estimate= disk_nodes > base_records
                                ? disk_nodes - base_records : 0;
      out_table->field[DELETED_ROWS]->set_notnull();
      out_table->field[DELETED_ROWS]->store(deleted_estimate, true);
    }
    else
      out_table->field[DELETED_ROWS]->set_null();
  }
  else
  {
    out_table->field[INDEX_SIZE]->set_null();
    out_table->field[DELETED_ROWS]->set_null();
  }

  // TOTAL_NODES
  out_table->field[TOTAL_NODES]->store(disk_nodes, true);

  // CACHED_NODES, MEMORY_SIZE
  if (ctx)
  {
    size_t nodes, mem_size;
    ctx->get_cache_info(&nodes, &mem_size);
    out_table->field[CACHED_NODES]->store(nodes, true);
    out_table->field[MEMORY_SIZE]->store(mem_size, true);
  }
  else
  {
    out_table->field[CACHED_NODES]->store(0ULL, true);
    out_table->field[MEMORY_SIZE]->store(0ULL, true);
  }

  if (ctx)
    ctx->release(false, share);

  return schema_table_store_record(thd, out_table);
}

static int vector_indexes_init(void *p)
{
  ST_SCHEMA_TABLE *schema= (ST_SCHEMA_TABLE *)p;
  schema->fields_info= Show::vector_indexes_fields;
  schema->fill_table= get_all_tables;
  schema->process_table= get_schema_vector_indexes_record;
  schema->idx_field1= TABLE_SCHEMA;
  schema->idx_field2= TABLE_NAME;
  schema->i_s_requested_object= OPEN_TABLE_ONLY | OPTIMIZE_I_S_TABLE;
  return 0;
}


static struct st_mysql_information_schema vi_descriptor =
{ MYSQL_INFORMATION_SCHEMA_INTERFACE_VERSION };

maria_declare_plugin(mhnsw)
{
  MYSQL_DAEMON_PLUGIN,
  &mhnsw_daemon, "mhnsw", "MariaDB plc",
  "A plugin for mhnsw vector index algorithm",
  PLUGIN_LICENSE_GPL, mhnsw_init, mhnsw_deinit, 0x0100, NULL,
  mhnsw_sys_vars, "1.0", MariaDB_PLUGIN_MATURITY_STABLE
},
{
  MYSQL_INFORMATION_SCHEMA_PLUGIN,
  &vi_descriptor,
  "VECTOR_INDEXES",
  "MariaDB plc",
  "Information about vector indexes",
  PLUGIN_LICENSE_GPL,
  vector_indexes_init,
  NULL,
  0x0100,
  NULL, NULL, "1.0",
  MariaDB_PLUGIN_MATURITY_GAMMA
}
maria_declare_plugin_end;
