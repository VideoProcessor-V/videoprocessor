#!/bin/bash
cd /d/codex/videoprocessor/r2-u5
while [ -e /d/codex/GPU-QUIET ]; do sleep 30; done
export VP_TEST_SHADER_DIR='D:\codex\videoprocessor\r2-u5\x64\Release\vprenderer' VP_TEST_ADAPTER=NVIDIA VP_TEST_GPU=hardware
for j in h5a_24_r1 h5a_60_r1; do
 ./x64/Release/VpScaleRender/VpScaleRender.exe cost/$j/job.txt > day0/$j.out 2>&1; echo "$j rc $? $(date -Is)" >> day0/summary.txt
done
echo DONE >> day0/summary.txt
