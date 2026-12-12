/*
   Unit tests for the blob read map of a HEAP handle.

   A row read materializes the blob columns in HP_INFO::blob_read and the
   blob columns that are part of a key (HP_INFO::blob_in_key).  Every other
   blob column keeps the chain pointer of the stored row in the record, and
   the read flags it in HP_INFO::blob_unread.  heap_update() compares such a
   column by its pointer only.

   Record layout (int4, blob b1, blob b2), unique hash keys on the int4
   column and on b2:
     byte 0:       null bitmap
     bytes 1-4:    int4 field
     bytes 5-6:    b1 packlength=2
     bytes 7-14:   b1 data pointer
     bytes 15-16:  b2 packlength=2
     bytes 17-24:  b2 data pointer
   reclength = 25, visible = 25, recbuffer = 32
*/

#include <my_global.h>
#include <my_sys.h>
#include <m_string.h>
#include <tap.h>
#include "heap.h"
#include "heapdef.h"

#define RM_REC_LENGTH    25
#define RM_REC_BUFFER    32
#define RM_INT_OFFSET    1
#define RM_B1_OFFSET     5
#define RM_B2_OFFSET     15
#define RM_PACKLEN       2

#define B1               0              /* index of b1 in blob_descs */
#define B2               1              /* index of b2 in blob_descs */


static void build_rm_record(uchar *rec, int32 id,
                            const uchar *b1, uint16 b1_len,
                            const uchar *b2, uint16 b2_len)
{
  memset(rec, 0, RM_REC_BUFFER);
  int4store(rec + RM_INT_OFFSET, id);
  int2store(rec + RM_B1_OFFSET, b1_len);
  memcpy(rec + RM_B1_OFFSET + RM_PACKLEN, &b1, sizeof(b1));
  int2store(rec + RM_B2_OFFSET, b2_len);
  memcpy(rec + RM_B2_OFFSET + RM_PACKLEN, &b2, sizeof(b2));
}


static const uchar *blob_ptr(const uchar *rec, uint offset)
{
  const uchar *ptr;
  memcpy(&ptr, rec + offset + RM_PACKLEN, sizeof(ptr));
  return ptr;
}


static void set_blob_ptr(uchar *rec, uint offset, const uchar *ptr)
{
  memcpy(rec + offset + RM_PACKLEN, &ptr, sizeof(ptr));
}


static int create_rm_table(const char *name, HP_SHARE **share,
                           HP_INFO **info)
{
  HP_KEYDEF keydef[2];
  HA_KEYSEG seg[2];
  HP_CREATE_INFO ci;
  HP_BLOB_DESC blob_desc[2];
  my_bool unused;

  memset(seg, 0, sizeof(seg));
  seg[0].type=      HA_KEYTYPE_BINARY;
  seg[0].start=     RM_INT_OFFSET;
  seg[0].length=    4;
  seg[0].charset=   &my_charset_bin;

  seg[1].type=      HA_KEYTYPE_VARTEXT4;
  seg[1].flag=      HA_BLOB_PART | HA_VAR_LENGTH_PART;
  seg[1].start=     RM_B2_OFFSET;
  seg[1].length=    4 + portable_sizeof_char_ptr;
  seg[1].bit_start= RM_PACKLEN;
  seg[1].charset=   &my_charset_bin;

  memset(keydef, 0, sizeof(keydef));
  keydef[0].keysegs=   1;
  keydef[0].seg=       &seg[0];
  keydef[0].algorithm= HA_KEY_ALG_HASH;
  keydef[0].flag=      HA_NOSAME;
  keydef[1].keysegs=   1;
  keydef[1].seg=       &seg[1];
  keydef[1].algorithm= HA_KEY_ALG_HASH;
  keydef[1].flag=      HA_NOSAME;

  blob_desc[B1].offset=     RM_B1_OFFSET;
  blob_desc[B1].packlength= RM_PACKLEN;
  blob_desc[B2].offset=     RM_B2_OFFSET;
  blob_desc[B2].packlength= RM_PACKLEN;

  memset(&ci, 0, sizeof(ci));
  ci.keys=           2;
  ci.keydef=         keydef;
  ci.reclength=      RM_REC_LENGTH;
  ci.max_records=    1000;
  ci.min_records=    10;
  ci.max_table_size= 1024 * 1024;
  ci.blob_descs=     blob_desc;
  ci.blob_count=     2;

  if (heap_create(name, &ci, share, &unused))
    return 1;
  if (!(*info= heap_open(name, 2)))
    return 1;
  heap_extra(*info, HA_EXTRA_NO_READCHECK);
  return 0;
}


static int read_by_id(HP_INFO *info, uchar *rec, int32 id)
{
  uchar key[4];
  int4store(key, id);
  return heap_rkey(info, rec, 0, key, 4, HA_READ_KEY_EXACT);
}


static void fill(uchar *buf, size_t len, uchar seed)
{
  size_t i;
  for (i= 0; i < len; i++)
    buf[i]= (uchar) (seed + i % 31);
}


/*
  Test: a blob column outside the read map keeps the chain pointer.

  b1 is left out of the read map, so the row read leaves the chain
  pointer of the stored row in the record and flags b1 as unread.  b2 is
  left out too, but it is part of a key, so it is materialized anyway.
  With b1 back in the read map the next read materializes it.
*/

static void test_unread_blob_keeps_chain_pointer(void)
{
  HP_SHARE *share;
  HP_INFO *info;
  uchar rec[RM_REC_BUFFER];
  uchar b1_one[300], b1_two[500];
  const uchar *chain;

  fill(b1_one, sizeof(b1_one), 'a');
  fill(b1_two, sizeof(b1_two), 'A');

  if (create_rm_table("test_rm_unread", &share, &info))
  {
    ok(0, "setup failed: %d", my_errno);
    skip(9, "setup failed");
    return;
  }

  ok(info->blob_in_key[B1] == FALSE && info->blob_in_key[B2] == TRUE,
     "blob_in_key: b1 not in a key, b2 in a key");
  ok(info->blob_read[B1] == TRUE && info->blob_read[B2] == TRUE,
     "a new handle reads every blob column");

  build_rm_record(rec, 1, b1_one, sizeof(b1_one),
                  (const uchar*) "key-one", 7);
  ok(heap_write(info, rec) == 0, "insert row 1");
  build_rm_record(rec, 2, b1_two, sizeof(b1_two),
                  (const uchar*) "key-two", 7);
  ok(heap_write(info, rec) == 0, "insert row 2");

  info->blob_read[B1]= FALSE;
  info->blob_read[B2]= FALSE;
  ok(read_by_id(info, rec, 2) == 0, "read row 2 without b1 and b2");
  chain= blob_ptr(info->current_ptr, RM_B1_OFFSET);
  ok(info->blob_unread[B1] == TRUE &&
     blob_ptr(rec, RM_B1_OFFSET) == chain,
     "b1 is unread and holds the chain pointer of the stored row");
  ok(info->blob_unread[B2] == FALSE &&
     memcmp(blob_ptr(rec, RM_B2_OFFSET), "key-two", 7) == 0,
     "b2 is part of a key and is materialized");

  info->blob_read[B1]= TRUE;
  ok(read_by_id(info, rec, 2) == 0, "read row 2 with b1");
  ok(info->blob_unread[B1] == FALSE &&
     memcmp(blob_ptr(rec, RM_B1_OFFSET), b1_two, sizeof(b1_two)) == 0,
     "b1 is materialized");

  ok(heap_check_heap(info, 0) == 0, "heap_check_heap");

  heap_drop_table(info);
  heap_close(info);
}


/*
  Test: every row read resets the unread flags.

  A row whose blobs are all empty has no continuation records, and its
  read returns before looking at any blob column.  It must still clear
  the flags the previous read left, or heap_update() would compare the
  blob of that row by pointer.
*/

static void test_unread_flags_reset_by_next_read(void)
{
  HP_SHARE *share;
  HP_INFO *info;
  uchar rec[RM_REC_BUFFER];
  uchar b1_one[300], b1_two[200];

  fill(b1_one, sizeof(b1_one), 'c');
  fill(b1_two, sizeof(b1_two), 'C');

  if (create_rm_table("test_rm_reset", &share, &info))
  {
    ok(0, "setup failed: %d", my_errno);
    skip(4, "setup failed");
    return;
  }

  build_rm_record(rec, 1, b1_one, sizeof(b1_one),
                  (const uchar*) "key-one", 7);
  ok(heap_write(info, rec) == 0, "insert row 1 with blobs");
  build_rm_record(rec, 2, NULL, 0, NULL, 0);
  ok(heap_write(info, rec) == 0, "insert row 2 with empty blobs");
  build_rm_record(rec, 3, b1_two, sizeof(b1_two),
                  (const uchar*) "key-three", 9);
  ok(heap_write(info, rec) == 0, "insert row 3 with blobs");

  info->blob_read[B1]= FALSE;
  ok(read_by_id(info, rec, 1) == 0 && info->blob_unread[B1] == TRUE,
     "read row 1: b1 unread");
  ok(read_by_id(info, rec, 2) == 0 && info->blob_unread[B1] == FALSE,
     "read row 2 with empty blobs: b1 no longer flagged");

  heap_drop_table(info);
  heap_close(info);
}


/*
  Test: a table scan honors the read map.
*/

static void test_scan_with_read_map(void)
{
  HP_SHARE *share;
  HP_INFO *info;
  uchar rec[RM_REC_BUFFER];
  uchar b1_one[300], b1_two[700];
  int err, rows= 0, unread= 0;

  fill(b1_one, sizeof(b1_one), 'd');
  fill(b1_two, sizeof(b1_two), 'D');

  if (create_rm_table("test_rm_scan", &share, &info))
  {
    ok(0, "setup failed: %d", my_errno);
    skip(2, "setup failed");
    return;
  }

  build_rm_record(rec, 1, b1_one, sizeof(b1_one),
                  (const uchar*) "key-one", 7);
  ok(heap_write(info, rec) == 0, "insert row 1");
  build_rm_record(rec, 2, b1_two, sizeof(b1_two),
                  (const uchar*) "key-two", 7);
  ok(heap_write(info, rec) == 0, "insert row 2");

  info->blob_read[B1]= FALSE;
  heap_scan_init(info);
  while ((err= heap_scan(info, rec)) != HA_ERR_END_OF_FILE)
  {
    if (err)
      continue;
    rows++;
    if (info->blob_unread[B1] && !info->blob_unread[B2])
      unread++;
  }
  ok(rows == 2 && unread == 2,
     "scan read %d rows, %d of them with b1 unread and b2 read",
     rows, unread);

  heap_drop_table(info);
  heap_close(info);
}


/*
  Test: heap_update() after a read that left a blob unread.

  The record holds the chain pointer of an unread blob, which is not its
  data.  An UPDATE that keeps the column passes the same pointer back,
  and the chain is kept.  An UPDATE that stores a value passes another
  pointer, and the value is written, even when its length and bytes are
  those of the current value: the record bytes of an unread column are
  never compared as data.

  Row 1 holds a 20-byte b1, stored in a single record whose chain pointer
  is also the address of its data, so a comparison of the record bytes
  would find the stored value equal and keep the chain.
*/

static void test_update_after_unread(void)
{
  HP_SHARE *share;
  HP_INFO *info;
  uchar old_rec[RM_REC_BUFFER], new_rec[RM_REC_BUFFER];
  uchar b1_one[20], b1_copy[20], b1_two[400];
  const uchar *chain_before, *chain_after;
  const uchar *row;

  fill(b1_one, sizeof(b1_one), 'e');
  fill(b1_two, sizeof(b1_two), 'E');
  memcpy(b1_copy, b1_one, sizeof(b1_copy));

  if (create_rm_table("test_rm_update", &share, &info))
  {
    ok(0, "setup failed: %d", my_errno);
    skip(9, "setup failed");
    return;
  }

  build_rm_record(new_rec, 1, b1_one, sizeof(b1_one),
                  (const uchar*) "key-one", 7);
  ok(heap_write(info, new_rec) == 0, "insert row 1");
  build_rm_record(new_rec, 2, b1_two, sizeof(b1_two),
                  (const uchar*) "key-two", 7);
  ok(heap_write(info, new_rec) == 0, "insert row 2");

  /* Keep b1: only the id changes */
  info->blob_read[B1]= FALSE;
  ok(read_by_id(info, old_rec, 2) == 0 && info->blob_unread[B1],
     "read row 2 without b1");
  /*
    heap_update() moves current_ptr off the row when it changes the key
    the handle is positioned by, so keep the row's own address.
  */
  row= info->current_ptr;
  chain_before= blob_ptr(row, RM_B1_OFFSET);
  memcpy(new_rec, old_rec, RM_REC_BUFFER);
  int4store(new_rec + RM_INT_OFFSET, 20);
  ok(heap_update(info, old_rec, new_rec) == 0, "update id 2 -> 20");
  chain_after= blob_ptr(row, RM_B1_OFFSET);
  ok(chain_after == chain_before, "b1 keeps its chain");

  info->blob_read[B1]= TRUE;
  ok(read_by_id(info, old_rec, 20) == 0 &&
     uint2korr(old_rec + RM_B1_OFFSET) == sizeof(b1_two) &&
     memcmp(blob_ptr(old_rec, RM_B1_OFFSET), b1_two, sizeof(b1_two)) == 0,
     "row 20 has the b1 of row 2");

  /* Store b1 of row 1: same length and bytes, another pointer */
  info->blob_read[B1]= FALSE;
  ok(read_by_id(info, old_rec, 1) == 0 && info->blob_unread[B1],
     "read row 1 without b1");
  row= info->current_ptr;
  chain_before= blob_ptr(row, RM_B1_OFFSET);
  memcpy(new_rec, old_rec, RM_REC_BUFFER);
  set_blob_ptr(new_rec, RM_B1_OFFSET, b1_copy);
  ok(heap_update(info, old_rec, new_rec) == 0, "update b1 of row 1");
  chain_after= blob_ptr(row, RM_B1_OFFSET);
  ok(chain_after != chain_before, "b1 is written to a new chain");
  hp_flush_pending_blob_free(info);

  info->blob_read[B1]= TRUE;
  ok(read_by_id(info, old_rec, 1) == 0 &&
     memcmp(blob_ptr(old_rec, RM_B1_OFFSET), b1_copy, sizeof(b1_copy)) == 0 &&
     heap_check_heap(info, 0) == 0,
     "row 1 has the new b1, heap_check_heap");

  heap_drop_table(info);
  heap_close(info);
}


int main(int argc __attribute__((unused)),
         char **argv __attribute__((unused)))
{
  MY_INIT("hp_test_blob_read_map");
  plan(28);

  diag("MDEV-43226 Materialize only the blob columns a statement reads");

  diag("Test 1: a blob column outside the read map keeps the chain pointer");
  test_unread_blob_keeps_chain_pointer();

  diag("Test 2: every row read resets the unread flags");
  test_unread_flags_reset_by_next_read();

  diag("Test 3: a table scan honors the read map");
  test_scan_with_read_map();

  diag("Test 4: heap_update() after a read that left a blob unread");
  test_update_after_unread();

  my_end(0);
  return exit_status();
}
