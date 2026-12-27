# restack.sh OLDBASE b1 b2 ...: b1 was amended (its old head = OLDBASE); moves b2.. each onto the one before
cd /tmp/claude-0/s/766661785213/scratchpad/partA/wt-ansi; old=$1; prev=$2; shift 2
for b in $@; do h=$(git rev-parse $b); git checkout -q $b; git rebase -q --onto $prev $old || { echo "CONFLICT at $b (old $h)"; exit 1; }; old=$h; prev=$b; done; git log --oneline -$(($#+2))
