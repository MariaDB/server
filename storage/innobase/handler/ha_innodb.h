/*****************************************************************************

Copyright (c) 2000, 2017, Oracle and/or its affiliates. All Rights Reserved.
Copyright (c) 2013, 2022, MariaDB Corporation.

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation; version 2 of the License.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1335 USA

*****************************************************************************/
#ifdef WITH_WSREP
#include "wsrep_api.h"
#include <mysql/service_wsrep.h>
#endif /* WITH_WSREP */

#include "table.h"

/* The InnoDB handler: the interface between MySQL and InnoDB. */

/** Prebuilt structures in an InnoDB table handle used within MySQL */
struct row_prebuilt_t;

/** InnoDB transaction */
struct trx_t;

/** Engine specific table options are defined using this struct */
struct ha_table_option_struct
{
	bool		page_compressed;	/*!< Table is using page compression
						if this option is true. */
	ulonglong	page_compression_level;	/*!< Table page compression level
						0-9. */
	uint		atomic_writes;		/*!< Use atomic writes for this
						table if this options is ON or
						in DEFAULT if
						innodb_use_atomic_writes.
						Atomic writes are not used if
						value OFF.*/
	uint		adaptive_hash_index;	/*!< DEFAULT, ON, OFF */
	uint		encryption;		/*!< DEFAULT, ON, OFF */
	ulonglong	encryption_key_id;	/*!< encryption key id  */
};

struct ha_index_option_struct
{
	uint		adaptive_hash_index;	/*!< DEFAULT, ON, OFF */
	ulonglong	complete_fields;
	ulonglong	bytes_from_incomplete_field;
	/** DEFAULT (0), YES (1), NO (2)
	DEFAULT means no fixed recommendation for this AHI parameter. */
	uint		for_equal_hash_point_to_last_record;
};

/** The class defining a handle to an Innodb table */
class ha_innobase final : public handler
{
public:
	ha_innobase(handlerton* hton, TABLE_SHARE* table_arg);
	~ha_innobase() override;

	/** @return the transaction that last modified the table definition
	@see dict_table_t::def_trx_id */
	ulonglong table_version() const override;

	/** Get the row type from the storage engine.  If this method returns
	ROW_TYPE_NOT_USED, the information in HA_CREATE_INFO should be used. */
        enum row_type get_row_type() const override;

        const char* table_type() const override;

	Table_flags table_flags() const override;

	ulong index_flags(uint idx, uint part, bool all_parts) const override;

	uint max_supported_keys() const override;

	uint max_supported_key_length() const override;

	uint max_supported_key_part_length() const override;

	const key_map* keys_to_use_for_scanning() override;

	void column_bitmaps_signal(bool mark_for_update) override;

	/** Opens dictionary table object using table name. For partition, we need to
	try alternative lower/upper case names to support moving data files across
	platforms.
	@param[in]	table_name	name of the table/partition
	@param[in]	norm_name	normalized name of the table/partition
	@param[in]	is_partition	if this is a partition of a table
	@param[in]	ignore_err	error to ignore for loading dictionary object
	@return dictionary table object or NULL if not found */
        static dict_table_t* open_dict_table(
		const char*		table_name,
		const char*		norm_name,
		bool			is_partition,
		dict_err_ignore_t	ignore_err);

	int open(const char *name, int mode, uint test_if_locked) override;

	/** Fetch or recalculate InnoDB table statistics */
	dberr_t statistics_init(dict_table_t *table, bool recalc);

	handler* clone(const char *name, MEM_ROOT *mem_root) override;

	int close(void) override;

#ifdef NOT_USED
	IO_AND_CPU_COST scan_time() override;
        double rnd_pos_time(ha_rows rows) override;
#endif
	int write_row(const uchar * buf) override;

	int update_row(const uchar * old_data, const uchar * new_data) override;

	int delete_row(const uchar * buf) override;

	bool was_semi_consistent_read() override;

	void try_semi_consistent_read(bool yes) override;

	void unlock_row() override;

	int index_init(uint index, bool sorted) override;

	int index_end() override;

	int index_read(
		uchar*			buf,
		const uchar*		key,
		uint			key_len,
		ha_rkey_function	find_flag) override;

	int index_read_last(uchar * buf, const uchar * key,
			    uint key_len) override;

        int index_next(uchar * buf) override;

	int index_next_same(uchar * buf, const uchar * key,
			    uint keylen) override;

	int index_prev(uchar * buf) override;

	int index_first(uchar * buf) override;

	int index_last(uchar * buf) override;

	/* Copy a cached MySQL row. If requested, also avoids
	overwriting non-read columns. */
	void copy_cached_row(uchar *to_rec, const uchar *from_rec,
				uint rec_length);
	int rnd_init(bool scan) override;

	int rnd_end() override;

	int rnd_next(uchar *buf) override;

	int rnd_pos(uchar * buf, uchar *pos) override;

	int ft_init() override;
	void ft_end() override { rnd_end(); }
	FT_INFO *ft_init_ext(uint flags, uint inx, String* key) override;
	int ft_read(uchar* buf) override;

	void position(const uchar *record) override;

	int info(uint) override;

	int analyze(THD* thd,HA_CHECK_OPT* check_opt) override;

	int optimize(THD* thd,HA_CHECK_OPT* check_opt) override;

	int discard_or_import_tablespace(my_bool discard) override;

	int extra(ha_extra_function operation) override;

	int extra_opt(ha_extra_function operation, ulong arg) override;

	int reset() override;

	int external_lock(THD *thd, int lock_type) override;

	int start_stmt(THD *thd, thr_lock_type lock_type) override;

	ha_rows records_in_range(
                uint                    inx,
                const key_range*        min_key,
                const key_range*        max_key,
                page_range*             pages) override;

	ha_rows estimate_rows_upper_bound() override;

	void update_create_info(HA_CREATE_INFO* create_info) override;

	int create(
		const char*		name,
		TABLE*			form,
		HA_CREATE_INFO*		create_info,
		bool			file_per_table,
		trx_t*			trx);

	int create(
		const char*		name,
		TABLE*			form,
		HA_CREATE_INFO*		create_info) override;

	int truncate() override;

	int delete_table(const char *name) override;

	int rename_table(const char* from, const char* to) override;
	int check(THD* thd, HA_CHECK_OPT* check_opt) override;
	int check_for_upgrade(HA_CHECK_OPT* check_opt) override;

	inline void reload_statistics();

	char* get_foreign_key_create_info() override;

        int get_foreign_key_list(THD *thd,
                                 List<FOREIGN_KEY_INFO> *f_key_list) override;

	int get_parent_foreign_key_list(
		THD*		thd,
		List<FOREIGN_KEY_INFO>*	f_key_list) override;

	bool can_switch_engines() override;

	bool referenced_by_foreign_key() const noexcept override;

	void free_foreign_key_create_info(char* str) override { my_free(str); }

	uint lock_count(void) const override;

	THR_LOCK_DATA** store_lock(
		THD*			thd,
		THR_LOCK_DATA**		to,
		thr_lock_type		lock_type) override;

	void init_table_handle_for_HANDLER() override;

	void get_auto_increment(
		ulonglong		offset,
		ulonglong		increment,
		ulonglong		nb_desired_values,
		ulonglong*		first_value,
		ulonglong*		nb_reserved_values) override;

	bool get_error_message(int error, String *buf) override;

	bool get_foreign_dup_key(char*, uint, char*, uint) override;

	uint8 table_cache_type() override;

	/**
	Ask handler about permission to cache table during query registration
	*/
	my_bool register_query_cache_table(
		THD*			thd,
		const char*		table_key,
		uint			key_length,
		qc_engine_callback*	call_back,
		ulonglong*		engine_data) override;

	int cmp_ref(const uchar* ref1, const uchar* ref2) override;

	/** On-line ALTER TABLE interface @see handler0alter.cc @{ */

	/** Check if InnoDB supports a particular alter table in-place
	@param altered_table TABLE object for new version of table.
	@param ha_alter_info Structure describing changes to be done
	by ALTER TABLE and holding data used during in-place alter.

	@retval HA_ALTER_INPLACE_NOT_SUPPORTED Not supported
	@retval HA_ALTER_INPLACE_INSTANT
	MDL_EXCLUSIVE is needed for executing prepare_inplace_alter_table()
	and commit_inplace_alter_table(). inplace_alter_table()
	will not be called.
	@retval HA_ALTER_INPLACE_COPY_NO_LOCK
	MDL_EXCLUSIVE in prepare_inplace_alter_table(), which can be downgraded
	to LOCK=NONE for rebuilding the table in inplace_alter_table()
	@retval HA_ALTER_INPLACE_COPY_LOCK
	MDL_EXCLUSIVE in prepare_inplace_alter_table(), which can be downgraded
	to LOCK=SHARED for rebuilding the table in inplace_alter_table()
	@retval HA_ALTER_INPLACE_NOCOPY_NO_LOCK
	MDL_EXCLUSIVE in prepare_inplace_alter_table(), which can be downgraded
	to LOCK=NONE for inplace_alter_table() which will not rebuild the table
	@retval HA_ALTER_INPLACE_NOCOPY_LOCK
	MDL_EXCLUSIVE in prepare_inplace_alter_table(), which can be downgraded
	to LOCK=SHARED for inplace_alter_table() which will not rebuild
	the table. */

	enum_alter_inplace_result check_if_supported_inplace_alter(
		TABLE*			altered_table,
		Alter_inplace_info*	ha_alter_info) override;

	/** Allows InnoDB to update internal structures with concurrent
	writes blocked (provided that check_if_supported_inplace_alter()
	did not return HA_ALTER_INPLACE_NO_LOCK).
	This will be invoked before inplace_alter_table().

	@param altered_table TABLE object for new version of table.
	@param ha_alter_info Structure describing changes to be done
	by ALTER TABLE and holding data used during in-place alter.

	@retval true Failure
	@retval false Success
	*/
	bool prepare_inplace_alter_table(
		TABLE*			altered_table,
		Alter_inplace_info*	ha_alter_info) override;

	/** Alter the table structure in-place with operations
	specified using HA_ALTER_FLAGS and Alter_inplace_information.
	The level of concurrency allowed during this operation depends
	on the return value from check_if_supported_inplace_alter().

	@param altered_table TABLE object for new version of table.
	@param ha_alter_info Structure describing changes to be done
	by ALTER TABLE and holding data used during in-place alter.

	@retval true Failure
	@retval false Success
	*/
	bool inplace_alter_table(
		TABLE*			altered_table,
		Alter_inplace_info*	ha_alter_info) override;

	/** Commit or rollback the changes made during
	prepare_inplace_alter_table() and inplace_alter_table() inside
	the storage engine. Note that the allowed level of concurrency
	during this operation will be the same as for
	inplace_alter_table() and thus might be higher than during
	prepare_inplace_alter_table(). (E.g concurrent writes were
	blocked during prepare, but might not be during commit).
	@param altered_table TABLE object for new version of table.
	@param ha_alter_info Structure describing changes to be done
	by ALTER TABLE and holding data used during in-place alter.
	@param commit true => Commit, false => Rollback.
	@retval true Failure
	@retval false Success
	*/
	bool commit_inplace_alter_table(
		TABLE*			altered_table,
		Alter_inplace_info*	ha_alter_info,
		bool			commit) override;
	/** @} */

	bool check_if_incompatible_data(
		HA_CREATE_INFO*		info,
		uint			table_changes) override;

	/** @name Multi Range Read interface @{ */

	/** Initialize multi range read @see DsMrr_impl::dsmrr_init
	@param seq
	@param seq_init_param
	@param n_ranges
	@param mode
	@param buf */
	int multi_range_read_init(
		RANGE_SEQ_IF*		seq,
		void*			seq_init_param,
		uint			n_ranges,
		uint			mode,
		HANDLER_BUFFER*		buf) override;

	/** Process next multi range read @see DsMrr_impl::dsmrr_next
	@param range_info */
	int multi_range_read_next(range_id_t *range_info) override;

	/** Initialize multi range read and get information.
	@see ha_myisam::multi_range_read_info_const
	@see DsMrr_impl::dsmrr_info_const
	@param keyno
	@param seq
	@param seq_init_param
	@param n_ranges
	@param bufsz
	@param flags
	@param cost */
	ha_rows multi_range_read_info_const(
		uint			keyno,
		RANGE_SEQ_IF*		seq,
		void*			seq_init_param,
		uint			n_ranges,
		uint*			bufsz,
		uint*			flags,
		page_range*		pr,
		ha_rows                 limit,
		Cost_estimate*		cost) override;

	/** Remember the leaf-page extent of an upcoming range
	scan so that multi_range_read_init() can size the
	read-ahead. */
	void advise_page_range(const page_range *scan_range) override
	{ readahead.advise(*scan_range); }

	/** Initialize multi range read and get information.
	@see DsMrr_impl::dsmrr_info
	@param keyno
	@param seq
	@param seq_init_param
	@param n_ranges
	@param bufsz
	@param flags
	@param cost */
	ha_rows multi_range_read_info(uint keyno, uint n_ranges, uint keys,
				      uint key_parts, uint* bufsz, uint* flags,
				      Cost_estimate* cost) override;

	int multi_range_read_explain_info(uint mrr_mode,
					  char *str, size_t size) override;

	/** Attempt to push down an index condition.
	@param[in] keyno MySQL key number
	@param[in] idx_cond Index condition to be checked
	@return idx_cond if pushed; NULL if not pushed */
	Item* idx_cond_push(uint keyno, Item* idx_cond) override;
	/* @} */

	/** Check if InnoDB is not storing virtual column metadata for a table.
	@param	s	table definition (based on .frm file)
	@return	whether InnoDB will omit virtual column metadata */
	static bool omits_virtual_cols(const TABLE_SHARE& s)
	{
		return s.frm_version<FRM_VER_EXPRESSSIONS && s.virtual_fields;
	}

	/** Push a primary key filter.
	@param[in]	pk_filter	filter against which primary keys
					are to be checked
	@retval	false if pushed (always) */
	bool rowid_filter_push(Rowid_filter *rowid_filter) override;

	bool can_convert_nocopy(const Field &field,
				const Column_definition& new_field) const
		override;

	/** @return whether innodb_strict_mode is active */
	static bool is_innodb_strict_mode(THD* thd);

	/** @return whether innodb_strict_mode is active */
	bool is_innodb_strict_mode()
	{ return is_innodb_strict_mode(m_user_thd); }
	Compare_keys
	compare_key_parts(const Field& old_field,
			  const Column_definition& new_field,
			  const KEY_PART_INFO& old_part,
			  const KEY_PART_INFO& new_part) const override;

	/** Check consistency between .frm indexes and InnoDB indexes
	Set HA_DUPLICATE_KEY_NOT_IN_ORDER if multiple unique index
	are not in the correct order.
	@param ib_table InnoDB table definition
	@retval true if not errors were found */
	bool check_index_consistency(const dict_table_t* ib_table) noexcept;
protected:
	bool
	can_convert_string(const Field_string* field,
			   const Column_definition& new_field) const;
	bool can_convert_varstring(
	    const Field_varstring* field,
	    const Column_definition& new_field) const;
	bool
	can_convert_blob(const Field_blob* field,
			 const Column_definition& new_field) const;

	dberr_t innobase_get_autoinc(ulonglong* value);
	dberr_t innobase_lock_autoinc();
	ulonglong innobase_peek_autoinc();
	dberr_t innobase_set_max_autoinc(ulonglong auto_inc);

	/** Resets a query execution 'template'.
	@see build_template() */
	void reset_template();

	/** Check the transaction is valid.
        @param altering_to_supported  whether an ALTER TABLE is being run
        to something else than ROW_FORMAT=COMPRESSED
        @retval 0 if the transaction is valid for the current operation
        @retval HA_ERR_TABLE_READONLY  if the table is read-only
        @retval HA_ERR_ROLLBACK        if the transaction has been aborted */
	int is_valid_trx(bool altering_to_supported= false) const noexcept;

	inline void update_thd(THD* thd);
	void update_thd();

	int general_fetch(uchar* buf, uint direction, uint match_mode);
	int change_active_index(uint keynr);
	/* @return true if it's necessary to switch current statement log
	format from STATEMENT to ROW if binary log format is MIXED and
	autoincrement values are changed in the statement */
	bool autoinc_lock_mode_stmt_unsafe() const override;
	dict_index_t* innobase_get_index(uint keynr);

#ifdef WITH_WSREP
	int wsrep_append_keys(
		THD *thd,
		Wsrep_service_key_type key_type,
		const uchar* record0,
		const uchar* record1);
#endif
	/** Builds a 'template' to the prebuilt struct.

	The template is used in fast retrieval of just those column
	values MySQL needs in its processing.
	@param whole_row true if access is needed to a whole row,
	false if accessing individual fields is enough */
	void build_template(bool whole_row);

	int info_low(uint, bool);

	/** The multi range read session object */
	DsMrr_impl		m_ds_mrr;

	/** Save CPU time with prebuilt/cached data structures */
	row_prebuilt_t*		m_prebuilt;

	/** Thread handle of the user currently using the handler;
	this is set in external_lock function */
	THD*			m_user_thd;

	/** buffer used in updates */
	uchar*			m_upd_buf;

	/** the size of upd_buf in bytes */
	size_t			m_upd_buf_size;

	/** Flags that specify the handler instance (table) capability. */
	Table_flags		m_int_table_flags;

	/** Index into the server's primary key meta-data table->key_info{} */
	uint			m_primary_key;

	/** this is set to 1 when we are starting a table scan but have
	not yet fetched any row, else false */
	bool			m_start_of_scan;

	/*!< match mode of the latest search: ROW_SEL_EXACT,
	ROW_SEL_EXACT_PREFIX, or undefined */
	uint			m_last_match_mode;

        /** If mysql has locked with external_lock() */
        bool                    m_mysql_has_locked;

	/** If true, disable the Rowid Filter. It is disabled when
	the engine is intialized for making rnd_pos() calls */
	bool                    m_disable_rowid_filter;

	/** Logical read-ahead of the leaf pages of a scan: the state of the
	scan and the functions that use it. The algorithm is described in
	ha_innodb.cc, in the comment "Logical read-ahead". */
	class ReadAhead
	{
	public:
          /** Window of a scan at its start, and after every
          new positioning: the number of leaves in the first batch */
          static constexpr uint initial_window= 4;

          /** limit_pages when there is no LIMIT */
          static constexpr uint8_t no_limit= 64;

          /** Forget everything, at the end of a statement */
          void reset() noexcept;

          /** Enable read-ahead for a scan whose largest window is
          'max_pages' leaves, capped so that one scan does not
          claim more than a small fraction of the buffer pool
          for in-flight prefetched pages. */
          void init(uint max_pages) noexcept;

          /** Arm with the largest window, unless already armed
          (full index scan or table scan) */
          void init_full() noexcept
          {
            if (!max_window)
              init(no_limit);
          }

          /** @return whether read-ahead is on for the current scan */
          bool armed() const noexcept { return window != 0; }

          /** Remember the leaf-page extent of an upcoming range scan,
          so that init() can size the read-ahead. */
          void advise(const page_range &extent) noexcept;

          /** Estimate the read-ahead page count from the scan's
          advised leaf-page extent (first_page, last_page),
          falling back to the LIMIT (limit_pages).
          @return leaf pages to read ahead (0 disables read-ahead) */
          uint window_for_extent() const noexcept;

          /** Set limit_pages from the LIMIT
          @param limit estimated rows to fetch
          @param rows_per_leaf  estimated records per leaf page */
          void set_limit(ha_rows limit, uint rows_per_leaf) noexcept;

          /** @param rev  whether the scan runs in reverse key order
          @return the last leaf the scan is estimated to read,
          where the read-ahead stops; 0 if unknown */
          uint32_t stop_leaf(bool rev) const noexcept
          { return rev ? first_page : last_page; }

          /** @return the number of leaves to collect when the scan is
          positioned: initial_window if the optimizer advised an
          extent of several leaves, otherwise half of it, because
          a one-row probe (MIN(), LIMIT 1) should not read many
          leaves; the window then grows as the scan proves that it
          consumes pages */
          uint first_batch() const noexcept
          {
            /* first_page and last_page are either both zero (unknown)
            or both nonzero (see advise()), so the extent spans several
            leaves if and only if they differ. */
            return std::min<uint>(window,
                                  initial_window >> (first_page == last_page));
          }

          /** Start read-ahead for a just-positioned scan:
          prefetch the collected leaves and set up the rolling cursor,
          so that general_fetch() can continue prefetching as the
          scan advances.
          @param space tablespace of the index
          @param batch leaves collected during the positioning
          @param rev whether the scan runs in reverse key order
          @param rows_per_leaf  estimated records per leaf page */
          void start(fil_space_t *space, const btr_ra_batch &batch,
                     bool rev, uint rows_per_leaf) noexcept;

          /** Called before each fetch of a scan.
          @return whether the rolling cursor is due to prefetch the
          next batch (about half of the previous batch was consumed) */
          bool refill_due() noexcept
          { return l1_page && countdown && !--countdown; }

          /** Prefetch the next batch of leaves for the ongoing scan,
          resuming from the rolling cursor.
          @param index          the index being scanned
          @param trx            transaction, for statistics
          @param rows_per_leaf  estimated records per leaf page */
          void refill(dict_index_t *index, trx_t *trx,
                      uint rows_per_leaf) noexcept;
	private:
          /** refill() for one scan direction
          @tparam rev  whether the scan runs in reverse key order */
          template<bool rev>
          void refill_dir(dict_index_t *index, trx_t *trx,
                          uint rows_per_leaf) noexcept;

          /** Harvest child pages from one level-1 page for refill_dir()
          @tparam rev  whether the scan runs in reverse key order
          @param index the index being scanned
          @param mtr   mini-transaction holding the index latch
          @param batch child pages collected so far
          @param l1    level-1 page to harvest from
          @param resume_child  last child already collected on l1;
                       updated to the last child collected
          @return the level-1 page to continue with (l1 itself if the
          batch became full), or 0 when the harvest is over */
          template<bool rev>
          uint32_t refill_l1(dict_index_t *index, mtr_t &mtr,
                             btr_ra_batch &batch, uint32_t l1,
                             uint32_t &resume_child) noexcept;

          /** First and last leaf page that the current range scan is
          estimated to touch, as advised by the optimizer via
          advise_page_range(); 0 if unknown (both or neither). Only the sizing and the
          stop leaf of the rolling read-ahead use them. */
          uint32_t first_page= 0;
          uint32_t last_page= 0;

          /** The rolling cursor. After the first positioning, only
          initial_window leaves are prefetched; the cursor makes
          general_fetch() keep prefetching as the scan advances.
          PAGE_LEVEL=1 page to resume from; 0 = no cursor */
          uint32_t l1_page= 0;

          /** child page number of the last node pointer that was read
          ahead from l1_page; 0 = resume from the page edge */
          uint32_t l1_child= 0;

          /** After this many more rows, prefetch the next batch */
          uint32_t countdown= 0;

          /** Current window: the leaves to prefetch in the next
          batch. Starts small, and refill() moves it toward
          max_window. 0 = read-ahead is off. */
          uint8_t window= 0;

          /** Largest window of the current scan, derived from the
          scan's estimated extent */
          uint8_t max_window= 0;

          /** true if the scan runs in reverse key order */
          bool reverse= false;

          /** Leaves to read ahead as derived from the LIMIT, computed
          in multi_range_read_info_const()
          (0 = the LIMIT is too small to benefit);
          buf_pool_t::READ_AHEAD_PAGES (64) if there is no LIMIT. */
          uint8_t limit_pages= no_limit;
          /* Keep the data members in the order that reset() assigns
          them: limit_pages is the only one that is nonzero there. */
	} readahead;

	/** Position the cursor like row_search_mvcc() does, while
	collecting the leaf pages to read ahead, then start the
	read-ahead. Kept out of line so that index_read() and
	general_fetch() carry no read-ahead locals when read-ahead
	is off. The scan direction is derived from mode and direction.
	@param buf         row buffer
	@param mode        search mode
	@param match_mode  0, ROW_SEL_EXACT, or ROW_SEL_EXACT_PREFIX
	@param direction   0, ROW_SEL_NEXT or ROW_SEL_PREV
	@return error code of row_search_mvcc() */
	ATTRIBUTE_NOINLINE
	dberr_t search_with_readahead(uchar *buf, page_cur_mode_t mode,
				      uint match_mode,
				      uint direction) noexcept;
};


/* Some accessor functions which the InnoDB plugin needs, but which
can not be added to mysql/plugin.h as part of the public interface;
the definitions are bracketed with #ifdef INNODB_COMPATIBILITY_HOOKS */

#ifndef INNODB_COMPATIBILITY_HOOKS
#error InnoDB needs MySQL to be built with #define INNODB_COMPATIBILITY_HOOKS
#endif

/** Get the file name and position of the MySQL binlog corresponding to the
 * current commit.
 */
extern void mysql_bin_log_commit_pos(THD *thd, ulonglong *out_pos, const char **out_file);

struct trx_t;

extern const struct _ft_vft ft_vft_result;

/** Structure Returned by ha_innobase::ft_init_ext() */
typedef struct new_ft_info
{
	struct _ft_vft		*please;
	struct _ft_vft_ext	*could_you;
	row_prebuilt_t*		ft_prebuilt;
	fts_result_t*		ft_result;
} NEW_FT_INFO;

/**
Allocates an InnoDB transaction for a MySQL handler object.
@return InnoDB transaction handle */
trx_t*
innobase_trx_allocate(
	MYSQL_THD	thd);	/*!< in: user thread handle */

/*********************************************************************//**
This function checks each index name for a table against reserved
system default primary index name 'GEN_CLUST_INDEX'. If a name
matches, this function pushes an warning message to the client,
and returns true.
@return true if the index name matches the reserved name */
bool
innobase_index_name_is_reserved(
	THD*		thd,		/*!< in/out: MySQL connection */
	const KEY*	key_info,	/*!< in: Indexes to be created */
	ulint		num_of_keys)	/*!< in: Number of indexes to
					be created. */
	MY_ATTRIBUTE((nonnull(1), warn_unused_result));

/** Parse hint for table and its indexes, and update the information
in dictionary.
@param[in]	thd		Connection thread
@param[in,out]	table		Target table
@param[in]	table_share	Table definition */
void
innobase_parse_hint_from_comment(
	THD*			thd,
	dict_table_t*		table,
	const TABLE_SHARE*	table_share);

/** Class for handling create table information. */
class create_table_info_t
{
public:
	/** Constructor.
	Used in two ways:
	- all but file_per_table is used, when creating the table.
	- all but name/path is used, when validating options and using flags. */
	create_table_info_t(
		THD*		thd,
		const TABLE*	form,
		HA_CREATE_INFO*	create_info,
		bool		file_per_table,
		trx_t*		trx = NULL);

	/** Initialize the object. */
	int initialize();

	/** Set m_tablespace_type. */
	void set_tablespace_type(bool table_being_altered_is_file_per_table);

	/** Create InnoDB foreign keys from MySQL alter_info. */
	dberr_t create_foreign_keys();

	/** Create the internal innodb table.
	@param create_fk	whether to add FOREIGN KEY constraints */
	int create_table(bool create_fk = true, bool strict= true);

  static void create_table_update_dict(dict_table_t* table, trx_t* trx,
                                       const HA_CREATE_INFO& info,
                                       const TABLE& t);

	/** Validates the create options. Checks that the options
	KEY_BLOCK_SIZE, ROW_FORMAT, DATA DIRECTORY, TEMPORARY & TABLESPACE
	are compatible with each other and other settings.
	These CREATE OPTIONS are not validated here unless innodb_strict_mode
	is on. With strict mode, this function will report each problem it
	finds using a custom message with error code
	ER_ILLEGAL_HA_CREATE_OPTION, not its built-in message.
	@return NULL if valid, string name of bad option if not. */
	const char* create_options_are_invalid();

	bool gcols_in_fulltext_or_spatial();

	/** Validates engine specific table options not handled by
	SQL-parser.
	@return NULL if valid, string name of bad option if not. */
	const char* check_table_options();

	/** Validate DATA DIRECTORY option. */
	bool create_option_data_directory_is_valid();

	/** Validate TABLESPACE option. */
	bool create_option_tablespace_is_valid();

	/** Prepare to create a table. */
	int prepare_create_table(const char* name, bool strict = true);

	void allocate_trx();

	/** Checks that every index have sane size. Depends on strict mode */
	bool row_size_is_acceptable(const dict_table_t& table,
				    bool strict) const;
	/** Checks that given index have sane size. Depends on strict mode */
	bool row_size_is_acceptable(const dict_index_t& index,
				    bool strict) const;

	/** Determines InnoDB table flags.
	If strict_mode=OFF, this will adjust the flags to what should be assumed.
	@retval true if successful, false if error */
	bool innobase_table_flags();

	/** Set flags and append '/' to remote path if necessary. */
	void set_remote_path_flags();

	/** Get table flags. */
	ulint flags() const
	{ return(m_flags); }

	/** Update table flags. */
	void flags_set(ulint flags) { m_flags |= flags; }

	/** Get table flags2. */
	ulint flags2() const
	{ return(m_flags2); }

	bool creating_stub() const { return UNIV_UNLIKELY(m_creating_stub); }

	/** Get trx. */
	trx_t* trx() const
	{ return(m_trx); }

	/** @return table name */
	const char* table_name() const { return(m_table_name); }

	/** @return the created table */
	dict_table_t *table() const { return m_table; }

	THD* thd() const { return(m_thd); }

private:
	/** Parses the table name into normal name and either temp path or
	remote path if needed.*/
	int
	parse_table_name(
		const char*	name);

	/** Create the internal innodb table definition. */
	int create_table_def();

	/** Connection thread handle. */
	THD*		m_thd;

	/** InnoDB transaction handle. Non-NULL only when
	create is invoked from an truncation operation.
	NULL for regular CREATE TABLE and ALTER TABLE,
	which build their own transaction internally. */
	trx_t*		m_trx;

	/** Information on table columns and indexes. */
	const TABLE*	m_form;

	/** Value of innodb_default_row_format */
	const ulong	m_default_row_format;

	/** Create options. */
	HA_CREATE_INFO*	m_create_info;

	/** Table name: {database}/{tablename} */
	char		m_table_name[FN_REFLEN];
	/** Table */
	dict_table_t*	m_table;

	/** Remote path (DATA DIRECTORY) or zero length-string */
	char		m_remote_path[FN_REFLEN]; // Absolute path of the table

	/** Local copy of srv_file_per_table. */
	bool		m_innodb_file_per_table;

	/** Allow file_per_table for this table either because:
	1) the setting innodb_file_per_table=on,
	2) it was explicitly requested by tablespace=innodb_file_per_table.
	3) the table being altered is currently file_per_table */
	bool		m_allow_file_per_table;

	/** After all considerations, this shows whether we will actually
	create a table and tablespace using file-per-table. */
	bool		m_use_file_per_table;

	/** Using DATA DIRECTORY */
	bool		m_use_data_dir;

	/** Table flags */
	ulint		m_flags;

	/** Table flags2 */
	ulint		m_flags2;

	/** Whether we are creating a stub table for importing. */
	const bool	m_creating_stub;
};

/**
Initialize the table FTS stopword list
@return TRUE if success */
ibool
innobase_fts_load_stopword(
/*=======================*/
	dict_table_t*	table,		/*!< in: Table has the FTS */
	trx_t*		trx,		/*!< in: transaction */
	THD*		thd)		/*!< in: current thread */
	MY_ATTRIBUTE((warn_unused_result));

/** Some defines for innobase_fts_check_doc_id_index() return value */
enum fts_doc_id_index_enum {
	FTS_INCORRECT_DOC_ID_INDEX,
	FTS_EXIST_DOC_ID_INDEX,
	FTS_NOT_EXIST_DOC_ID_INDEX
};

/**
Check whether the table has a unique index with name FTS_DOC_ID_INDEX
on the Doc ID column.
@return the status of the FTS_DOC_ID index */
fts_doc_id_index_enum
innobase_fts_check_doc_id_index(
	const dict_table_t*	table,		/*!< in: table definition */
	const TABLE*		altered_table,	/*!< in: MySQL table
						that is being altered */
	ulint*			fts_doc_col_no)	/*!< out: The column number for
						Doc ID */
	MY_ATTRIBUTE((warn_unused_result));

/**
Check whether the table has a unique index with name FTS_DOC_ID_INDEX
on the Doc ID column in MySQL create index definition.
@return FTS_EXIST_DOC_ID_INDEX if there exists the FTS_DOC_ID index,
FTS_INCORRECT_DOC_ID_INDEX if the FTS_DOC_ID index is of wrong format */
fts_doc_id_index_enum
innobase_fts_check_doc_id_index_in_def(
	ulint		n_key,		/*!< in: Number of keys */
	const KEY*	key_info)	/*!< in: Key definitions */
	MY_ATTRIBUTE((warn_unused_result));

/**
Copy table flags from MariaDB TABLE into an InnoDB table object.
Those flags are stored in .frm file and end up in the MySQL table object,
but are frequently used inside InnoDB so we keep their copies into the
InnoDB table object.
@param innodb_table  InnoDB table
@param table         MariaDB table handle */
void innobase_copy_frm_flags_from_table(dict_table_t *innodb_table,
                                        const TABLE *table) noexcept;

/** Set up base columns for virtual column
@param[in]	table	the InnoDB table
@param[in]	field	MySQL field
@param[in,out]	v_col	virtual column to be set up */
void
innodb_base_col_setup(
	dict_table_t*	table,
	const Field*	field,
	dict_v_col_t*	v_col);

/** Set up base columns for stored column
@param[in]	table	InnoDB table
@param[in]	field	MySQL field
@param[in,out]	s_col	stored column */
void
innodb_base_col_setup_for_stored(
	const dict_table_t*	table,
	const Field*		field,
	dict_s_col_t*		s_col);

/** whether this is a stored generated column */
#define innobase_is_s_fld(field) ((field)->vcol_info && (field)->stored_in_db())

/** Converts a search mode flag understood by MySQL to a flag understood
by InnoDB.
@param[in]	find_flag	MySQL search mode flag.
@return	InnoDB search mode flag. */
page_cur_mode_t
convert_search_mode_to_innobase(
	enum ha_rkey_function	find_flag);

/** Commits a transaction in an InnoDB database.
@param[in]	trx	Transaction handle. */
void
innobase_commit_low(
	trx_t*	trx);

extern my_bool	innobase_stats_on_metadata;

/** Calculate Record Per Key value.
Need to exclude the NULL value if innodb_stats_method is set to "nulls_ignored"
@param[in]	index	InnoDB index.
@param[in]	i	The column we are calculating rec per key.
@param[in]	records	Estimated total records.
@return estimated record per key value */
/* JAN: TODO: MySQL 5.7  */
typedef float rec_per_key_t;
rec_per_key_t
innodb_rec_per_key(
	dict_index_t*	index,
	ulint		i,
	ha_rows		records);

/** Build template for the virtual columns and their base columns
@param[in]	table		MySQL TABLE
@param[in]	ib_table	InnoDB dict_table_t
@param[in,out]	s_templ		InnoDB template structure
@param[in]	add_v		new virtual columns added along with
				add index call */
void
innobase_build_v_templ(
	const TABLE*		table,
	const dict_table_t*	ib_table,
	dict_vcol_templ_t*	s_templ,
	const dict_add_v_col_t*	add_v = nullptr);

/** callback used by MySQL server layer to initialized
the table virtual columns' template
@param[in]	table		MySQL TABLE
@param[in,out]	ib_table	InnoDB dict_table_t */
void
innobase_build_v_templ_callback(
        const TABLE*	table,
        void*		ib_table);

/** Callback function definition, used by MySQL server layer to initialized
the table virtual columns' template */
typedef void (*my_gcolumn_templatecallback_t)(const TABLE*, void*);

/** Convert MySQL column number to dict_table_t::cols[] offset.
@param[in]	field	non-virtual column
@return	column number relative to dict_table_t::cols[] */
unsigned
innodb_col_no(const Field* field)
	MY_ATTRIBUTE((nonnull, warn_unused_result));

/** Get the maximum integer value of a numeric column.
@param field   column definition
@return maximum allowed integer value */
ulonglong innobase_get_int_col_max_value(const Field *field)
	MY_ATTRIBUTE((nonnull, warn_unused_result));

/********************************************************************//**
Helper function to push frm mismatch error to error log and
if needed to sql-layer. */
void
ib_push_frm_error(
	THD*		thd,		/*!< in: MySQL thd */
	dict_table_t*	ib_table,	/*!< in: InnoDB table */
	TABLE*		table,		/*!< in: MySQL table */
	ulint		n_keys,		/*!< in: InnoDB #keys */
	bool		push_warning);	/*!< in: print warning ? */

/** Check each index part length whether they not exceed the max limit
@param[in]	max_field_len	maximum allowed key part length
@param[in]	key		MariaDB key definition
@return true if index column length exceeds limit */
MY_ATTRIBUTE((warn_unused_result))
bool too_big_key_part_length(size_t max_field_len, const KEY& key);

/** Adjust the persistent statistics after rebuilding ALTER TABLE.
Remove statistics for dropped indexes, add statistics for created indexes
and rename statistics for renamed indexes.
@param table InnoDB table that was rebuilt by ALTER TABLE
@param trx   user transaction
@param copy       caller is from COPY algorithm */
void alter_stats_rebuild(dict_table_t *table, trx_t *trx,
			 bool copy=false) noexcept;

/** Find an auto-generated foreign key constraint identifier.
@param table   InnoDB table
@return the next number to assign to a constraint */
ulint dict_table_get_foreign_id(const dict_table_t &table) noexcept;

/** Generate a foreign key constraint name for an anonymous constraint.
@param id_nr    sequence to allocate identifiers from
@param name     table name
@param foreign  foreign key */
void dict_create_add_foreign_id(ulint *id_nr, const char *name,
                                dict_foreign_t *foreign) noexcept;
