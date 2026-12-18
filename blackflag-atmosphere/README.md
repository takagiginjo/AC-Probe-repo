# Black Flag Resynced Atmosphere v0.3 EXP
Target: PC / DX12, captured game 1.0.9. Experimental, runtime verification required.

## Installation
- Start from a game installation that launches cleanly; back up saves/config.
- Use full add-on support ReShade. Extract the combined package beside the game executable (both .addon64 files plus the BlackFlagAtmosphere-DXC folder).
- Remove the old standalone RenoDX Black Flag addon and the DX12 probe addon from the game folder before launching. Do not run the old Atmosphere addon in parallel. No .fx shaders, forge changes or extra ASI loader required.
- Open ReShade Home and select **Black Flag Atmosphere** and **Black Flag Color and Effects**. The two modules form the same package but have distinct control panels. Grade settings use a separate ReShade config namespace; copy your RenoDX values manually.
- Native effects start disabled on a clean config. Click Suggested values (75% fog, 200% vector blur, 100% contact shadows, 150% GTAO, 0% CAS sharpening), then adjust. All native settings auto-save. The existing v0.1 Enabled setting is honored. 100% = original.
- The Clear Caribbean button is only a starting preset (50% coolness, 70% color-filter strength and bloom), not a reproduction of the screenshot. Native grade is off and defaults are neutral on a clean config. Enable RenoDX grading to use the grading controls; adjust color-filter and effects independently.

## Rendering
- Fog: native volumetric extinction, 0–200% (not a fullscreen haze filter).
- Motion blur: both captured native CS_CalculateBlurParams shader variants, 0–300%; scales the blur-only camera/object vector strength before the native cap and tile processing. Does not rewrite raw temporal or DLSS vectors. Native shutter/clamp may limit visible gain.
- Contact shadows: native CS_ScreenSpaceShadowBend 0–200%, native default. This is NOT SSAO/GTAO/HBAO and is not a replacement for true AO. The separate GTAO control is described below.
- Native GTAO: both captured GTAOSpatialFilterVertical shader variants, 0–200%. The scalar final visibility is modified after normal/depth-weighted filtering, so 0% gives unoccluded visibility, 100% is original, and 200% squares the original normalized visibility. Ambient shadow strength only; not radius/sample count. Does not disable RTGI or replace bounced lighting, and requires the engine to execute these passes and consume their results.
- Native CAS sharpening: captured ConstrastAdaptiveSharpenPass, 0–100%. At zero, the original center RGB sample is copied and native alpha is preserved. At 25–75%, native sharpening weights are attenuated. Independent of temporal reconstruction, other upscaler-specific sharpening or driver filters. Leave at 100% if the graphics PSO is incompatible.
- Native effects use exact captured shader hashes, in-memory DXIL assembly/validation and original layouts. Unmatched or failed variants use the original pipeline. CAS uses a full graphics PSO clone; GTAO uses compute PSOs.
- Color grade: pinned RenoDX AP1 grading, native SDR/HDR LUT generation, exposure/contrast/highlights/shadows/saturation/dechroma/flare/coolness/filter and local-exposure strength/shoulder/toe. Original SDR/HDR tonemap curves, UI, video, and swapchain are retained; no forced HDR mode.
- Bloom: original scene bloom gain. Native vignette: 0=off, 100=original, above 100 strengthens. CA: 0=off, bounded radial scene-colour red/blue offsets in texel units, with finite/nonnegative sample checks, local contrast rejection, border fade and capped channel deltas. Designed to avoid the green/magenta band issue. Subtler by design. Only the captured 0x0C178D3A scene-composition variant is targeted for bloom/CA/vignette; other settings/quality modes may not use it.
- The color addon is derived from RenoDX source (MIT, Carlos Lopez Jr; game addon Copyright 2026 Musa Haji; https://github.com/clshortfuse/renodx at e691f0d015c06cb155d6892773a938a2e4458b33). License included. No copied proprietary game dumps in this repo.

## Verify
1. Launch clean with native effects disabled and grade off, effects at native values. Check HUD/menus and loading.
2. Enable native effects; verify matched/ready/bind counts and BlackFlagAtmosphere.log. Compare 100 vs 200 vs 300% blur while Edward sprints and rotates camera; test DLAA and Quality separately. Check 0 vs 100% fog, 100 vs 150% contact shadows, and 0/100/150/200% GTAO. Check CAS 100/50/0% in a stationary scene at both DLAA and Quality.
3. Try the grade controls in daylight, interiors, dusk; compare SDR/HDR if available. LUT changes may wait for game LUT regeneration. Toggle native vignette 0/100/150 and CA 0/25/100; check HUD, borders, close walls and cutscenes. If the green/magenta artifacts persist turn CA off and report the mode and scene.
4. If crash or no effects: remove both addon64 files; keep original game files untouched. Share logs and which slider/scene caused it. Disable suspect module individually.
