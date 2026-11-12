#!/bin/bash
cd /d/codex/videoprocessor/r2-u5
P="python -I scratch/u5_driver.py"
W="--work D:/codex/scaling-sweep-u5"
S=/d/codex/videoprocessor/r2-u5/quality.summary.txt
echo "start $(date -Is) pid $$" > $S


$P render $W --sweeps 2 > quality-render.log 2>&1; echo "render rc $? $(date -Is)" >> $S
$P score $W --sweeps 2 > quality-score.log 2>&1; echo "score rc $? $(date -Is)" >> $S
echo DONE >> $S
