Fork: https://github.com/billslack2/libplacebo
Branch: codex/vp-master-beta
Commit: a89f8241bfd6c5f5affaa9c3ce39fa2b1767b8c7
Upstream: a83aaeb4e60fdd7ed01619885f4f42bb0ef34eaa (API 387)
API: 388; fix version: 0; PE architecture: x86-64
Source state: clean committed source, including the previously shipped translated-ROI-copy patch.
Runtime pl_version(): v7.388.0 (v7.387.0-12-ga89f8241)
DLL: libplacebo-388.dll
DLL SHA256: 93a9292d31accf606dc9d5289225138e55942a9b03978401320137aaa9ecbb88
Source archive: libplacebo-7.388.0-vp-source.zip
Source archive SHA256: 66a63ad2a2dbcc7fc17ce2483f5b03db4b07b55163f70291a48fa74340b3dbc9
Build: MSYS2 mingw64 GCC 16.1.0; Meson 1.11.2; Ninja 1.13.2; x64 Release -O3.
D3D11, shaderc, lcms2 and libdovi enabled; Vulkan/OpenGL and glslang disabled.
Dependencies: shaderc 2026.2.1; SPIRV-Cross 0.68.0; lcms2 2.19; libdovi 3.4.0.
All 15 native library suites passed, including D3D11 hardware/WARP, ROI copy,
analysis crop, timers, and original/custom/original gamut restoration.
All eight transitive runtime DLLs remain byte-identical to stable.
Pinned submodules:
74d8a6cb930c68ef617b202c3ff3c59d919e086b 3rdparty/Vulkan-Headers (v1.4.345)
 97b54ca9e75f5303507699d27c6b4f4efe4641a1 3rdparty/fast_float (v6.1.0-275-g97b54ca)
 73db193f853e2ee079bf3ca8a64aa2eaf6459043 3rdparty/glad (v0.1.11a-302-g73db193)
 15206881c006c79667fe5154fe80c01c65410679 3rdparty/jinja (3.1.6)
 297fc8e356e6836a62087949245d09a28e9f1b13 3rdparty/markupsafe (3.0.3)
 242f35efa067a46c595645eeda7b1771ea1f83b1 demos/3rdparty/nuklear (4.12.8)

Upstream refresh: 2026-10-29. Includes gamut LUT range clamping (ed5d8d70)
and neutral chroma code correction (4828f628). VP gamut overflow correction
remains experimental and defaults Off; it is preserved after the upstream stage.
Stable 7.360.1 remains unchanged. API 388 headers/import library and DLL must
be consumed together; do not rename this DLL to libplacebo-377.dll.
The historical translated ROI patch is retained as provenance and is already
committed in this source; do not apply it again. Full source includes submodules.
Library tests are not live player/HDMI or perceptual gamut qualification.

VP-V patched build (2026-12-08): bin/libplacebo-388.dll is NOT upstream's binary.
It is upstream 388 source (a89f8241, the archive above) plus VP-V patches
0001-0005 (limited-range output clamp keeping BTB/WTW on all channels;
optional rgba32f FBOs output_fbo_float32/fbo_float32; the fork export
pl_mpv_user_shader_set_texture; identity PQ pass-through skipping redundant
linearize/delinearize round-trip so BTB/WTW stay unclipped and GPU pow() ULP
drift is eliminated).
Build: MSYS2 mingw64 GCC 16.2.0; Meson 1.12.1; Ninja 1.13.2; x64 Release -O3
(options as in VP-FORK.md).
Exports: upstream 539 + pl_mpv_user_shader_set_texture (540; the .def lists it).
Every import resolves in the bundled runtime DLLs, which are upstream, unchanged.
lib/libplacebo-388.lib unchanged (identical 540 exports).
DLL SHA256: 2208732b6fb9f7a768f1ae8b9f86ce5e7e1d717bfd79ba48d81bdf0416785b39
Complete patched source archive SHA256: 1c835fe2d853ce76cb3d02fdc24256d44997f9680fc5500ec7bb8a368c89eedc
API 388 fixed the output encoding after PRE_OUTPUT hooks, so VP's
OutputEncodingRepair stays off. GPU check (pending, coordinator): BetaGpuTests code 40 -> 40, 980 -> 980.

Patch 0005 gated (2026-12-09, audit A-H1): the identity PQ pass-through is now
opt-in via pl_color_map_params.vpv_identity_pq_passthrough (default false,
appended after the deprecated fields so every upstream field keeps its offset;
feature macro PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH). Callers that do
not set it (Bill's code, the Original pathway) get upstream's round-trip bit for
bit; only the VP-V pathway opts in (CoreSegments.inl). The patched header ships
as include/libplacebo/shaders/colorspace.h (overrides 3rdparty/libplacebo-beta;
otherwise identical to it). Rebuilt from the same source + 0001-0005 with the same
toolchain/options (ninja incremental: colorspace.c, renderer.c and dependents).
Exports unchanged (540); lib/libplacebo-388.lib unchanged.
DLL SHA256: 57c0eb5e6e6daa6c61292cb62e4ac05b7ef849c2a8c2f6fc0378e7366c9725d5
(supersedes the 2208732b... DLL above).


Batch 2A.3 combined F77 + F125 gated rebuild (2026-12-24):
Rebuilt from clean base archive libplacebo-7.388.0-vp-source.zip (a89f8241, SHA256
66a63ad2a2dbcc7fc17ce2483f5b03db4b07b55163f70291a48fa74340b3dbc9) with patches
0003, 0004, 0005 (opt-in identity PQ), 0006 (F77 Option B: default-OFF atomic
switch pl_vpv_set/get_limited_range_btb_wtw; false = exact Bill 16..235/240,
true = BT.709/BT.2100 footroom/headroom 1..254 / 4..1019 preserving 40 & 980),
and 0007 (F125: default-OFF atomic switch pl_vpv_set/get_dark_scene_peak_clamp;
false = exact Bill measure_peak, true = clamp refined peak <= frame_max).
Build: MSYS2 mingw64 GCC 16.2.0; Meson 1.12.1; Ninja 1.13.2; x64 Release -O3.
Native meson test: 17 Ok / 0 Fail (including colorspace.c F77/F125 toggle checks
and real D3D11 GPU dark-scene peak clamp on PQ 0.25 ~5.154 nits:
off=92.274 nits, on=5.035 nits, restored=92.274 nits across all 3 DXGI adapters).
Exports: 544 (540 prior + 4 pl_vpv_* switch symbols; lib/libplacebo-388.def and
lib/libplacebo-388.lib regenerated; include/libplacebo/colorspace.h added).
DLL SHA256: 46B8D018EF951ABCBAFFD536C553D5C609EDA48E690A7D26AB60DC944D9181CC
(supersedes 57c0eb5e... above).
