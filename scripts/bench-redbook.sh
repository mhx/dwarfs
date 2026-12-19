#!/usr/bin/env bash
# Grid search of segmenter settings for cdimage/redbook.
# Usage: bench-redbook.sh INPUT_DIR [RESULTS_CSV]
# Override any list through the environment, e.g. ORDERS="path none".
set -euo pipefail

readonly CATEGORY=cdimage/redbook
readonly MKDWARFS=${MKDWARFS:-build/mkdwarfs}
readonly DWARFSEXTRACT=${DWARFSEXTRACT:-build/dwarfsextract}
read -ra ORDERS <<<"${ORDERS:-path revpath similarity nilsimsa none}"
read -ra LOOKBACKS <<<"${LOOKBACKS:-0 5 10 15 20 30}"
read -ra WINDOWS <<<"${WINDOWS:-4 6 8 12 16 18 20 24}"
read -ra STEPS <<<"${STEPS:-1 2 3 4}"
read -ra BLOOMS <<<"${BLOOMS:-10}"

die() { echo "error: $*" >&2; exit 1; }

[[ $# -ge 1 && -d $1 ]] || die "usage: $0 INPUT_DIR [RESULTS_CSV]"
[[ -x $MKDWARFS ]] || die "not executable: $MKDWARFS"
[[ -x $DWARFSEXTRACT ]] || die "not executable: $DWARFSEXTRACT"

readonly input=$1
readonly results=${2:-redbook-results.csv}
IFS= read -r -d '' input_dir < <(realpath -ez -- "$input")
for output in "$results" "$results.log"; do
  IFS= read -r -d '' output_path < <(realpath -mz -- "$output")
  if [[ $output_path == "$input_dir" || $output_path == "${input_dir%/}/"* ]]; then
    die "output must be outside INPUT_DIR: $output"
  fi
done
[[ ! -e $results ]] || die "refusing to overwrite $results"

work=$(mktemp -d)
readonly work
trap 'rm -rf "$work"' EXIT

seconds_since() { awk -v a="$1" -v b="$EPOCHREALTIME" 'BEGIN { printf "%.2f", b - a }'; }

# prints: status,create_seconds,extract_seconds,bytes
measure() {
  local order=$1 lookback=$2 window=$3 step=$4 bloom=$5
  local image=$work/image.dwarfs start create extract

  start=$EPOCHREALTIME
  if ! "$MKDWARFS" -i "$input" -o "$image" --force --categorize \
    --log-level=error --no-progress \
    --order="$CATEGORY::$order" \
    --max-lookback-blocks="$CATEGORY::$lookback" \
    --window-size="$CATEGORY::$window" \
    --window-step="$CATEGORY::$step" \
    --bloom-filter-size="$CATEGORY::$bloom" \
    --compression="$CATEGORY::flac:level=8" 2>>"$results.log"; then
    echo "mkdwarfs_failed,,,"
    return
  fi
  create=$(seconds_since "$start")

  rm -rf "$work/out" && mkdir "$work/out"
  start=$EPOCHREALTIME
  if ! "$DWARFSEXTRACT" -i "$image" -o "$work/out" 2>>"$results.log"; then
    echo "extract_failed,$create,,"
    return
  fi
  extract=$(seconds_since "$start")

  if ! diff -rq "$input" "$work/out" >>"$results.log"; then
    echo "mismatch,$create,$extract,"
    return
  fi
  echo "ok,$create,$extract,$(stat -c %s "$image")"
}

# with no lookback there is no segmenting, so window and step have no effect
redundant() {
  [[ $1 == 0 && ($2 != "${WINDOWS[0]}" || $3 != "${STEPS[0]}") ]]
}

echo "order,lookback,window,step,bloom,status,create_s,extract_s,bytes" >"$results"

for order in "${ORDERS[@]}"; do
  for lookback in "${LOOKBACKS[@]}"; do
    for window in "${WINDOWS[@]}"; do
      for step in "${STEPS[@]}"; do
        for bloom in "${BLOOMS[@]}"; do
          redundant "$lookback" "$window" "$step" && continue
          row=$order,$lookback,$window,$step,$bloom
          row+=,$(measure "$order" "$lookback" "$window" "$step" "$bloom")
          echo "$row" | tee -a "$results"
        done
      done
    done
  done
done

report() {
  echo
  echo "$1"
  { head -1 "$results"; awk -F, '$6 == "ok"' "$results" | sort -t, "${@:2}" | sed -n '1,10p'; } |
    awk -F, '{ for (i = 1; i <= NF; i++) printf "%-11s", $i; print "" }'
}

report "Smallest:" -k9,9n -k7,7n
report "Fastest to create:" -k7,7n -k9,9n
