S=/tmp/claude-0/s/766661785213/scratchpad; f=$1; out=$2; shift; shift; a=; for c in $@; do a="$a --config $S/partA/cfg/$c.toml"; done
nice python3 $S/wt-a/tools/format_corpus_sweep.py --fmt $f --baseline ${BASE:-$S/tools/fmt-partA-base2} $a --jobs 2 --summary $S/partA/$out.md $S/corpus $EXTRA > $S/partA/$out.log 2>&1; echo exit $? >> $S/partA/$out.log
