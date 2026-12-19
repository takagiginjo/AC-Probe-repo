# NFS Rivals Probe v0.1.1

Experimental read-only DX11 ReShade full-add-on diagnostic, targeting NFS Rivals (PC x64). F7 triggers a short capture of the next three presented frames. It logs shader hashes, actual D3D11 texture identities/formats/dimensions, all eight render target and compute UAV slots, pixel/compute texture reads, candidate motion/depth resources, screen-sized passes and their order, constant buffer sizes and reflected variables. It dumps selected vertex/pixel/compute shader bytecode. It does not alter rendering, game files, networking, FPS or gameplay. The probe does not read texture pixels or constant buffer values: velocity encoding, camera jitter and the precise HUD boundary still need to be verified. Deferred-context recording order may differ from execution order; formats are heuristics, not proof. Separate geometry and fullscreen/compute budgets prevent repeated G-buffer draws from consuming the entire pass trace; limits can still miss unusual or very busy stages.

## Capture
1. Use offline mode. Remove other gameplay/graphics injection add-ons temporarily. Use the 64-bit ReShade 6.7.3 full add-on build (DX10/11/12) and copy only 00-NFSRivals-Probe.addon64 next to the game executable.
2. Enable native motion blur if available; keep native resolution and the normal graphics settings. Start a drive, accelerate and steer, then press F7 briefly. The capture is three frames; brief diagnostic hitching is normal. After about five seconds, press F7 again while another car moves across the view, ideally during a chase.
3. Optionally capture a third scene at rest with a moving police/traffic car. Exit normally. Send 00-NFSRivals-Probe.log, the 00-NFSRivals-Probe-shaders directory and ReShade.log in a ZIP. Record resolution, graphics settings and installed mods. The log is overwritten on each new session; archive it before restarting.
4. Remove the probe after capture. It is not intended for use on public TurboRivals servers. If startup fails, remove the add-on and return ReShade.log.

All game-specific implementation decisions await capture evidence.
