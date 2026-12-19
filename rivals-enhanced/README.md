# NFS Rivals Enhanced v0.3 — experimental

Install only the new 00-NFSRivals-Enhanced.addon64 beside the executable with full-addon ReShade 6.7.3. Remove all old versions and probes. Test offline. Keep native motion blur enabled.

The opening page is now Lighting / Tonemapping / CA (select Motion Blur in Settings page at the top). No lower panel scroll is required to switch. Start by setting exposure to +100 (one stop), then reset. See the grade status and HDR/FXAA applied/matched counters. If neither applies, provide ReShade.log and an overlay screenshot. If anything goes black, disable scene grade.

- VMB: 8/16 taps with screen-stable symmetric stratification to break long streak bands, gentler mask-boundary and vector-difference handling, speed-dependent center weight, new defaults native 10%, auto 25%, depth 0%, shutter softness 55%; quality 16 default. New V3 keys intentionally avoid carrying the earlier Quality/native/flow/softness defaults; sliders can all be set to zero. Camera reprojection, no confirmed per-object motion.
- Lighting: exposure, contrast, shadows, highlights, saturation, gamma, color temperature, tone shoulder and CA. Neutral default; native HDR scene before stock tone map preferred, exact native FXAA input fallback (display-referred, not HDR) if no HDR grade applied that frame. View-format checks, no unrecognized passes, no backbuffer injection. One extra pass only when non-neutral. HDR grading is post-processing not editing physical lights. LDR fallback cannot recover clipped highlights.
- DLAA: still pending valid unscaled motion, scene projection/jitter and object transforms. Use the separate v0.2 temporal probe; remove this addon first.

Runtime behavior and appearance require the user's game test; the CI tests validate C++ build and both embedded HLSL shaders only. No original game bytecode distributed.
