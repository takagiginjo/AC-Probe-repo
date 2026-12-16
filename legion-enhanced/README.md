Legion Enhanced v0.2: ReShade 6.8 full addon support. Replace old addon; open Add-ons panel and select Legion Enhanced. Native shader candidates show cumulative match counts. Suppression defaults off, automatically disarms after 60 presented frames; use offline only. F9/F10 remain available. Velocity metadata shows dimensions and last observed resource state, not pixel contents. No motion blur or pre-HUD injection yet. Candidate classifications unverified.
## v0.3 capture
Ctrl+F6 or Capture atmosphere in the overlay records eight frames of unique fullscreen PS and CS passes, shader bytecode and graphics render target metadata in Legion-Capture-* next to the game executable. This does not read pixels, descriptor bindings or constant buffers. Disable suppression before recording.

## v0.4
Ctrl+F6 adds tracked SRV/UAV/CBV descriptor metadata, depth target, small and 3D texture metadata. Captures are sampled unique pass signatures, not a complete GPU trace. CBV ranges are metadata only, no buffer or texture readback. Tracking may increase CPU overhead.

## v0.5 experimental velocity readback
Ctrl+F7 or Dump velocity captures a fresh, same-graphics-queue scene-sized RG16 velocity candidate only when a tracked submitted barrier reports a shader-readable state. Writes raw tightly packed RG16, info and false-color PPM preview. One-shot GPU synchronization may stall. No motion blur is applied; state tracking and encoding are experimental. If skipped, send log. Ctrl+F6 remains unchanged.
