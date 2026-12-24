# push.sh PART,PART.. : copy the scripts and start a CI round
R=/c/Users/g1004/orca/workspaces/lazyverilog/review-281; S=/c/Users/g1004/claudentity-dogfood/reviews/301-scripts; cd $R || exit
[ "$(git branch --show-current)" = kjoonha/review-301 ] || { echo "wrong branch"; exit 1; }
rm -rf .review; mkdir .review; cp $S/*.py $S/*.sh .review/; rm -f .review/lsp_client.py; sed -i "s/matrix: {part: \[.*\]}/matrix: {part: [$1]}/" .github/workflows/review-301.yml
git add -A; git commit -qm "ci: review of #301, $1" ; git push -q 2>&1 | grep -v "^remote\|warning"; sleep 4; gh run list -R lazyverilog/LazyVerilog --branch kjoonha/review-301 --limit 1 --json databaseId --jq '.[0].databaseId'
