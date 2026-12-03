# Runs $query serially and then in the workers, and compares the two by an order-independent checksum of its column r.
# rebuilt_on_disk: the parallel run made more disk tables than the serial one, so a worker's container went to Aria.
--disable_query_log
SET @pq_save_switch= @@optimizer_switch;
SET SESSION optimizer_switch='derived_merge=off';
--let $pq_check= SELECT CONCAT_WS(' ', COUNT(*), SUM(CRC32(r)), BIT_XOR(CRC32(r))) FROM ($query) pq_d
SET SESSION parallel_worker_threads=0;
FLUSH STATUS;
--let $pq_serial= `$pq_check`
--let $pq_disk_serial= query_get_value(SHOW SESSION STATUS LIKE 'Created_tmp_disk_tables', Value, 1)
SET SESSION parallel_worker_threads=4;
FLUSH STATUS;
--let $pq_parallel= `$pq_check`
--let $pq_ran= query_get_value(SHOW SESSION STATUS LIKE 'Parallel_queries_executed', Value, 1)
--let $pq_disk= query_get_value(SHOW SESSION STATUS LIKE 'Created_tmp_disk_tables', Value, 1)
SET SESSION optimizer_switch= @pq_save_switch;
if (`SELECT '$pq_serial' <> '$pq_parallel'`)
{
  --echo serial:   $pq_serial
  --echo parallel: $pq_parallel
  --die the workers' result differs from the serial one
}
--echo $query
--eval SELECT $pq_ran > 0 AS ran_in_the_workers, $pq_disk > $pq_disk_serial AS rebuilt_on_disk
--enable_query_log
