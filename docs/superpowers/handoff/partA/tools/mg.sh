#!/bin/bash
# mg.sh N : squash merge PR N if all checks but macOS are green
S=/tmp/claude-0/s/766661785213/scratchpad; R=repos/lazyverilog/lazyverilog; n=$1
h=$(gh api $R/pulls/$n --jq .head.sha); t=$(gh api $R/pulls/$n --jq .title); b=$(gh api $R/pulls/$n --jq .head.ref)
c=$(gh api "$R/commits/$h/check-runs?per_page=100" --jq '.check_runs[]|select(.name|test("macos")|not)|"\(.conclusion)"' | sort | uniq -c); echo "$n ${h:0:7}: $c"
echo "$c" | grep -qv "success\|skipped" && { echo "NOT GREEN"; exit 1; }; [ -z "$c" ] && { echo "NO CHECKS"; exit 1; }
gh api "$R/commits/$h/check-runs?per_page=100" --jq '.check_runs[]|select(.name|test("macos"))|"  \(.name[17:29]) \(.status) \(.conclusion)"'
gh api "$R/commits/$h/check-runs?per_page=100" --jq '.check_runs[]|select((.name|test("macos")) and .conclusion=="failure")|.name' | grep -q . && { echo "MACOS FAILURE"; exit 1; }
cd /home/user/LazyVerilog; git fetch -q origin main $b
git log --format=%H --no-merges origin/main..$h | tail -1 | xargs git log -1 --format=%b > $S/m$n.txt; [ -s $S/body$n.txt ] && cp $S/body$n.txt $S/m$n.txt; [ -s $S/m$n.txt ] || { echo "NO BODY"; exit 1; }
for i in 1 2 3 4; do m=$(gh api $R/pulls/$n --jq .mergeable); [ "$m" = null ] || break; sleep 3; done; [ "$m" = true ] || { echo "mergeable=$m"; exit 1; }
gh api -X PUT $R/pulls/$n/merge -f merge_method=squash -f sha=$h -f commit_title="$t (#$n)" -F commit_message=@$S/m$n.txt --jq '"MERGED \(.sha)"' && echo "#$n merged (macOS not waited for)" >> $S/LEDGER.md
for r in $(gh api "$R/actions/runs?head_sha=$h&per_page=20" --jq '.workflow_runs[]|select(.name=="CI" and .status!="completed")|.id'); do gh api -X POST $R/actions/runs/$r/cancel >/dev/null && echo "cancelled leftover PR run $r"; done
