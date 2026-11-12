#!/bin/bash
cd /d/codex/videoprocessor/r2-u5
S=/d/codex/videoprocessor/r2-u5/chain.summary.txt
echo "start $(date -Is)" > $S
run(){ powershell -NoProfile -ExecutionPolicy Bypass -File 'D:\codex\videoprocessor\r2-u5\scratch\u5_cost.ps1' "$@" ; echo "chunk $* rc $? $(date -Is)" >> $S; }
for k in 1 2 3; do
  run -Rate 24 -Rep $k
  run -Rate 60 -Rep $k -Arms ctrl_ewa,cnn_artcnn,cnn_fsrcnnx
  run -Rate 60 -Rep $k -Arms c_l4s,h5a,aa_ewa
done
echo DONE >> $S
