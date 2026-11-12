#!/bin/bash
cd /d/codex/videoprocessor/r2-u5
export U5_HOLD=8 U5_SKIP=ctrl_ewa,aa_ewa,cnn_fsrcnnx,c_l4s,c_ewalanczos,c_lanczos,c_catmull,h5a,h5b,h5c
python -I scratch/u5_driver.py render --work D:/codex/scaling-sweep-u5 --sweeps 2 > artcnn-render.log 2>&1
echo "artcnn render rc $? $(date -Is)" > artcnn.summary.txt
