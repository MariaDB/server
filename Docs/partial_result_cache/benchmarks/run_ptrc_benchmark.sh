#!/usr/bin/env bash
set -euo pipefail

client=mariadb
user=
socket=
database=
out=
runs=5
warmup=1
usage() {
  echo "Usage: $0 --socket SOCKET --database DB [--mysql PATH] [--user NAME] [--out DIR] [--runs N] [--warmup N]"
}
while (( $# )); do
  if (( $# < 2 )) && [[ $1 != -h && $1 != --help ]]; then
    usage >&2
    exit 2
  fi
  case "$1" in
    --mysql) client=$2 ;;
    --user) user=$2 ;;
    --socket) socket=$2 ;;
    --database) database=$2 ;;
    --out) out=$2 ;;
    --runs) runs=$2 ;;
    --warmup) warmup=$2 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
  esac
  shift 2
done
if [[ ! $socket || ! $database || ! $runs =~ ^[1-9][0-9]*$ ||
      ! $warmup =~ ^(0|[1-9][0-9]*)$ ]]; then
  usage >&2
  exit 2
fi
if [[ $out ]]; then
  mkdir "$out"
else
  out=$(mktemp -d "${TMPDIR:-/tmp}/mariadb-jlc.XXXXXXXX")
fi
sql=$(cd "$(dirname "$0")/sql" && pwd)
query=$(cat "$sql/nlj_case4.sql")
db=("$client" --no-defaults --socket="$socket" --batch --raw
    --skip-column-names --database="$database")
if [[ $user ]]; then db+=("--user=$user"); fi
"${db[@]}" -e 'SELECT VERSION(),@@optimizer_switch,@@max_join_lookup_cache_size' > "$out/environment.txt"
setup() {
  cat "$sql/session_setup.sql"
  printf "SET optimizer_switch='join_lookup_cache=%s';\n" "$1"
}

# Statistics belong to the statement's connection. Use a fresh session
# for each ANALYZE, separate from all measured executions.
for mode in off on; do
  {
    setup "$mode"
    printf 'EXPLAIN FORMAT=JSON %s\n' "$query"
  } | "${db[@]}" > "$out/$mode.plan"
  {
    setup "$mode"
    printf 'ANALYZE FORMAT=JSON %s\n' "$query"
    cat "$sql/capture_status.sql"
  } | "${db[@]}" > "$out/$mode.analyze"
done

printf 'mode\tround\tmicroseconds\n' > "$out/summary.tsv"
for ((i=1; i<=warmup+runs; ++i)); do
  modes=(off on)
  if ((i%2 == 0)); then modes=(on off); fi
  for mode in "${modes[@]}"; do
    file="$out/$mode-$i"
    {
      setup "$mode"
      echo 'SET @start=NOW(6);'
      printf '%s\n' "$query"
      echo 'SELECT TIMESTAMPDIFF(MICROSECOND,@start,NOW(6));'
    } | "${db[@]}" > "$file.raw"
    sed '$d' "$file.raw" > "$file.rows"
    if [[ $i == 1 && $mode == off ]]; then
      test -s "$file.rows"
    else
      cmp "$out/off-1.rows" "$file.rows"
    fi
    if ((i > warmup)); then
      printf '%s\t%d\t%s\n' "$mode" "$((i-warmup))" "$(tail -1 "$file.raw")" >> "$out/summary.tsv"
    fi
  done
done
echo "Results and plans: $out"
