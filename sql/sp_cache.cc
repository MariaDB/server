/* Copyright (c) 2002, 2012, Oracle and/or its affiliates. All rights reserved.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA */

#include "mariadb.h"
#include "sql_priv.h"
#include "unireg.h"
#ifdef USE_PRAGMA_IMPLEMENTATION
#pragma implementation
#endif
#include "sp_cache.h"
#include "sp_head.h"

static mysql_mutex_t Cversion_lock;
static ulong volatile Cversion= 1;


/*
  Cache of stored routines.
*/

class sp_cache
{
public:
  sp_cache();
  ~sp_cache();

  /**
   Inserts a sp_head object into a hash table.

   @returns Success status
     @return TRUE Failure
     @return FALSE Success
  */
  inline bool insert(sp_head *sp)
  {
    return my_hash_insert(&m_hashtable, (const uchar *)sp);
  }

  inline sp_head *lookup(char *name, size_t namelen)
  {
    return (sp_head *) my_hash_search(&m_hashtable, (const uchar *)name,
                                      namelen);
  }

  inline void remove(sp_head *sp)
  {
    my_hash_delete(&m_hashtable, (uchar *)sp);
  }

  /**
    Remove all elements from a stored routine cache if the current
    number of elements exceeds the argument value.

    @param[in] upper_limit_for_elements  Soft upper limit of elements that
                                         can be stored in the cache.
  */
  void enforce_limit(ulong upper_limit_for_elements)
  {
    if (m_hashtable.records > upper_limit_for_elements)
      my_hash_reset(&m_hashtable);
  }

private:
  void init();
  void cleanup();

  /* All routines in this cache */
  HASH m_hashtable;
public:
  void clear();
}; // class sp_cache

#ifdef HAVE_PSI_INTERFACE
static PSI_mutex_key key_Cversion_lock;

static PSI_mutex_info all_sp_cache_mutexes[]=
{
  { &key_Cversion_lock, "Cversion_lock", PSI_FLAG_GLOBAL}
};

static void init_sp_cache_psi_keys(void)
{
  const char* category= "sql";
  int count;

  if (PSI_server == NULL)
    return;

  count= array_elements(all_sp_cache_mutexes);
  PSI_server->register_mutex(category, all_sp_cache_mutexes, count);
}
#endif

/* Initialize the SP caching once at startup */

void sp_cache_init()
{
#ifdef HAVE_PSI_INTERFACE
  init_sp_cache_psi_keys();
#endif

  mysql_mutex_init(key_Cversion_lock, &Cversion_lock, MY_MUTEX_INIT_FAST);
}


/*
  Clear the cache *cp and set *cp to NULL.

  SYNOPSIS
    sp_cache_clear()
    cp  Pointer to cache to clear

  NOTE
    This function doesn't invalidate other caches.
*/

void sp_cache_clear(sp_cache **cp)
{
  sp_cache *c= *cp;

  if (c)
  {
    delete c;
    *cp= NULL;
  }
}


void sp_cache_end()
{
  mysql_mutex_destroy(&Cversion_lock);
}


/*
  Insert a routine into the cache.

  SYNOPSIS
    sp_cache_insert()
     cp  The cache to put routine into
     sp  Routine to insert.

  TODO: Perhaps it will be more straightforward if in case we returned an
        error from this function when we couldn't allocate sp_cache. (right
        now failure to put routine into cache will cause a 'SP not found'
        error to be reported at some later time)
*/

void sp_cache_insert(sp_cache **cp, sp_head *sp)
{
  sp_cache *c;

  if (!(c= *cp))
  {
    if (!(c= new sp_cache()))
      return;                                   // End of memory error
  }
  /* Reading a ulong variable with no lock. */
  sp->set_sp_cache_version(Cversion);
  DBUG_PRINT("info",("sp_cache: inserting: %s", ErrConvDQName(sp).ptr()));
  c->insert(sp);
  *cp= c;                                       // Update *cp if it was NULL
}


/*
  Cache key of a routine: the database name, a 0x00 byte and the weights of
  the routine name.

  The key must be the same for all spellings of a name which find the same
  row in mysql.proc, otherwise a session loads several copies of one routine,
  each package copy having its own package variables.

  The database name is compared as binary, like mysql.proc.db. The name is
  compared using the collation of mysql.proc.name, utf8mb3_general_ci. It is
  used explicitly, and not through system_charset_info, as the latter does
  not have to be the collation of mysql.proc.name. HASH only treats keys of
  equal length as equal, while equal names can have different lengths in
  bytes (e.g. "s" and U+017F), so the key stores the weights of the name
  rather than the name itself. The 0x00 byte cannot be a part of a name,
  which keeps e.g. `a.b`.`c` and `a`.`b.c` apart.
*/

#define SP_CACHE_KEY_CS (&my_charset_utf8mb3_general_ci)

/* A name has at most as many characters as bytes, 2 bytes of weight each */
static inline size_t sp_cache_key_max_length(const Database_qualified_name *n)
{
  return n->m_db.length + 1 + n->m_name.length * 2;
}

/*
  The longest possible key, for the buffer in sp_cache_lookup(): a database
  name of NAME_LEN bytes, the 0x00 separator and the weights of a package
  routine name "package.routine", which is at most NAME_LEN * 2 + 1 bytes,
  with 2 bytes of weights for every byte: NAME_LEN + 1 + (NAME_LEN * 2 + 1) * 2
  = NAME_LEN * 5 + 3. One more byte is left as a reserve.
*/
static const size_t SP_CACHE_KEY_BUF_LENGTH= NAME_LEN * 5 + 4;


/*
  Write the cache key to dst, which has sp_cache_key_max_length() bytes.

  RETURN
    The length of the key
*/

static size_t sp_cache_write_key(char *dst, const Database_qualified_name *name)
{
  size_t length= name->m_db.length;
  memcpy(dst, name->m_db.str, length);
  dst[length++]= '\0';
  return length + SP_CACHE_KEY_CS->strnxfrm(dst + length,
                                            name->m_name.length * 2,
                                            (uint) name->m_name.length,
                                            name->m_name.str,
                                            name->m_name.length, 0);
}


/*
  Make the cache key of a routine, allocated on mem_root.

  RETURN
    The key, or {NULL,0} in case of out of memory
*/

LEX_CSTRING sp_cache_make_key(MEM_ROOT *mem_root,
                              const Database_qualified_name *name)
{
  char *str= (char *) alloc_root(mem_root, sp_cache_key_max_length(name));
  if (!str)
    return {NULL, 0};
  return {str, sp_cache_write_key(str, name)};
}


/*
  Look up a routine in the cache.
  SYNOPSIS
    sp_cache_lookup()
      cp    Cache to look into
      name  Name of rutine to find

  NOTE
    An obsolete (but not more obsolete then since last
    sp_cache_flush_obsolete call) routine may be returned.

  RETURN
    The routine or
    NULL if the routine not found.
*/

sp_head *sp_cache_lookup(sp_cache **cp, const Database_qualified_name *name)
{
  char buf[SP_CACHE_KEY_BUF_LENGTH];
  sp_cache *c= *cp;
  if (! c)
    return NULL;
  DBUG_ASSERT(sp_cache_key_max_length(name) <= sizeof(buf));
  return c->lookup(buf, sp_cache_write_key(buf, name));
}


/*
  Invalidate all routines in all caches.

  SYNOPSIS
    sp_cache_invalidate()

  NOTE
    This is called when a VIEW definition is created or modified (and in some
    other contexts). We can't destroy sp_head objects here as one may modify
    VIEW definitions from prelocking-free SPs.
*/

void sp_cache_invalidate()
{
  DBUG_PRINT("info",("sp_cache: invalidating"));
  thread_safe_increment(Cversion, &Cversion_lock);
}


/**
  Remove an out-of-date SP from the cache.

  @param[in] cp  Cache to flush
  @param[in] sp  SP to remove.

  @note This invalidates pointers to sp_head objects this thread
  uses. In practice that means don't call this function when
  inside SP'.
*/

void sp_cache_remove(sp_cache **cp, sp_head **sp)
{
  (*cp)->remove(*sp);
  *sp= NULL;
}

/**
  Return the current global version of the cache.
*/

ulong sp_cache_version()
{
  return Cversion;
}


/**
  Enforce that the current number of elements in the cache don't exceed
  the argument value by flushing the cache if necessary.

  @param[in] c  Cache to check
  @param[in] upper_limit_for_elements  Soft upper limit for number of sp_head
                                       objects that can be stored in the cache.
*/
void
sp_cache_enforce_limit(sp_cache *c, ulong upper_limit_for_elements)
{
 if (c)
   c->enforce_limit(upper_limit_for_elements);
}

/*************************************************************************
  Internal functions
 *************************************************************************/

extern "C" const uchar *hash_get_key_for_sp_head(const void *ptr, size_t *plen,
                                                 my_bool);
extern "C" void hash_free_sp_head(void *p);

const uchar *hash_get_key_for_sp_head(const void *ptr, size_t *plen, my_bool)
{
  auto sp= static_cast<const sp_head *>(ptr);
  *plen= sp->m_cache_key.length;
  return reinterpret_cast<const uchar *>(sp->m_cache_key.str);
}


void hash_free_sp_head(void *p)
{
  sp_head *sp= (sp_head *)p;
  sp_head::destroy(sp);
}


sp_cache::sp_cache()
{
  init();
}


sp_cache::~sp_cache()
{
  my_hash_free(&m_hashtable);
}


void
sp_cache::init()
{
  my_hash_init(key_memory_sp_cache, &m_hashtable, &my_charset_bin, 0, 0, 0,
               hash_get_key_for_sp_head, hash_free_sp_head, 0);
}


void
sp_cache::cleanup()
{
  my_hash_free(&m_hashtable);
}

void sp_cache::clear()
{
  my_hash_reset(&m_hashtable);
}

void Sp_caches::sp_caches_clear()
{
  sp_cache_clear(&sp_proc_cache);
  sp_cache_clear(&sp_func_cache);
  sp_cache_clear(&sp_package_spec_cache);
  sp_cache_clear(&sp_package_body_cache);
}

void Sp_caches::sp_caches_empty()
{
  if (sp_proc_cache)
    sp_proc_cache->clear();
  if (sp_func_cache)
    sp_func_cache->clear();
  if (sp_package_spec_cache)
    sp_package_spec_cache->clear();
  if (sp_package_body_cache)
    sp_package_body_cache->clear();
}
