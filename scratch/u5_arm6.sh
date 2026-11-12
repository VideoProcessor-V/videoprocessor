#!/bin/bash
cd /d/codex/videoprocessor/r2-u5
export U5_ARM6=cnn_fsrcnnx
P="python -I scratch/u5_driver.py"; W="--work D:/codex/scaling-sweep-u5"
S=/d/codex/videoprocessor/r2-u5/arm6.summary.txt
echo "start $(date -Is)" > $S
$P plan $W --sweeps 4 > arm6-plan.log 2>&1; echo "plan rc $?" >> $S
$P prepare $W --sweeps 4 > arm6-prepare.log 2>&1; echo "prepare rc $?" >> $S
$P render $W --sweeps 4 > arm6-render.log 2>&1; echo "render rc $? $(date -Is)" >> $S
$P score $W --sweeps 4 > arm6-score.log 2>&1; echo "score rc $? $(date -Is)" >> $S
echo DONE >> $S
