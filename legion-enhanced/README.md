Legion Enhanced v0.2: ReShade 6.8 full addon support. Replace old addon; open Add-ons panel and select Legion Enhanced. Native shader candidates show cumulative match counts. Suppression defaults off, automatically disarms after 60 presented frames; use offline only. F9/F10 remain available. Velocity metadata shows dimensions and last observed resource state, not pixel contents. No motion blur or pre-HUD injection yet. Candidate classifications unverified.
## v0.3 capture
Ctrl+F6 or Capture atmosphere in the overlay records eight frames of unique fullscreen PS and CS passes, shader bytecode and graphics render target metadata in Legion-Capture-* next to the game executable. This does not read pixels, descriptor bindings or constant buffers. Disable suppression before recording.

## v0.4
Ctrl+F6 adds tracked SRV/UAV/CBV descriptor metadata, depth target, small and 3D texture metadata. Captures are sampled unique pass signatures, not a complete GPU trace. CBV ranges are metadata only, no buffer or texture readback. Tracking may increase CPU overhead.

## v0.5 experimental velocity readback
Ctrl+F7 or Dump velocity captures a fresh, same-graphics-queue scene-sized RG16 velocity candidate only when a tracked submitted barrier reports a shader-readable state. Writes raw tightly packed RG16, info and false-color PPM preview. One-shot GPU synchronization may stall. No motion blur is applied; state tracking and encoding are experimental. If skipped, send log. Ctrl+F6 remains unchanged.

## v0.6 graphics experiment
Install addon as before; place LegionGraphics.fx in reshade-shaders/Shaders (standard ReShade.fxh required), reload effects and enable LegionGraphicsLab. EnableMB defaults off; other controls neutral. Uses final ReShade color including HUD, not native pre-HUD. Motion blur binds an existing typed RG16_FLOAT SRV only if tracked as full shader_resource on the runtime graphics queue; otherwise fails closed. No new barriers or live readback. Vector scale is experimental. Native bloom/fog unchanged. Disable native motion blur for testing. Existing Ctrl+F6/F7 preserved.

## v0.7 HUD boundary probe
Remove/disable LegionGraphics.fx from v0.6. Ctrl+F8 or overlay button records three frames of scene-sized draws (including indexed UI candidates), indirect commands, compute dispatches, texture copies and command-list submission markers. Recording sequence is not GPU execution order. Compare normal gameplay with HUD disabled if available, plus pause menu. Ctrl+F7 and Ctrl+F6 retained. No final-frame effect binding, no native injection yet.

## v0.8 HUD isolation
At 1920x1080 only: Ctrl+F9 tests shader 21a3a0d9f4563834 (direct four-vertex fullscreen draw); Ctrl+F10 tests 9ee9db43c534ff61 (direct indexed draw). Both require one render target, no depth attachment, and one instance. Ctrl+F11 stops. Tests expire at 180 frames or five seconds, whichever comes first. Overlay shows cumulative match/skip counts. Keep old LegionGraphics.fx disabled. Compare each test separately in gameplay and send screenshots plus addon log. No pre-HUD injection or custom effects yet. Suppression may cause black/stale frames, and already recorded commands cannot be restored retroactively.

## v0.9 scene boundary marker
Ctrl+F12 toggles a five-second diagnostic: replay candidate A's exact four-vertex draw then clear its bound 1080p single-sample color target to neutral gray. No shader state changes, no final-frame fallback. Skips if inside a tracked native render pass. This is a solid marker, not desaturation. If HUD remains colored over gray, report screenshot/log. Existing diagnostic shortcuts retained. No custom graphics yet.
