# NFS Rivals Enhanced v0.2 — VMB 2.0 + HDR Grade experimental

Install only 00-NFSRivals-Enhanced.addon64 next to the game executable with ReShade 6.7.3 full addon support; remove old probes. Leave native motion blur on. Test offline. The previous v0.1 VMB worked in the user's game; the current changes still need runtime testing.

## Controls
- VMB Original / Off / Vector 2.0 / debug; independent from HDR grade. Performance 8, Quality 16 shutter taps; center and validation reads in addition.
- Native mask rejection 0–100%, default 40%; the old full-strength boolean default is relaxed. Auto vector rejection 0–100%, default 45%. Optional depth rejection default 0. Shutter softness default 30%; length and intensity adjust separately. If native mask/auto rejection was previously turned off, that setting migrates to 0%.
- HDR scene grading on exact native pre-tonemap input before FXAA and HUD: exposure, contrast, shadows, highlights (negative rolls off bright HDR values), saturation, gamma, temperature, radial chromatic aberration. Neutral values skip the extra pass completely. CA 0–5 px at edge; default 0. Stock tone curves, bloom, color grading LUT and downstream UI remain in place. This is HDR post-process grading, not changing individual lights. An added fullscreen HDR pass is used only when a grade is changed. Stock fallback if dimensions, format, viewport, resources or shader variant are unrecognized.
- Live tone counters. Reset lighting and CA returns neutral values. Test effects individually; if any black frame, disable HDR grade, send screenshot and ReShade.log.

## DLAA
The 15 captured frames showed full-resolution R8G8_UNORM camera-reprojected motion already scaled/clamped for blur, native FXAA after tonemapping, and no confirmed previous object transforms or raster jitter. Genuine DLAA requires validated unclipped motion in previous-frame convention plus consistent jitter. Do not confuse this blur buffer with a ready DLAA input. No DLAA/DLSS integration in v0.2.

No original game shader bytecode is packaged.
