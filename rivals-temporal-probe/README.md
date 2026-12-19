# NFS Rivals Temporal Input Probe v0.2

Diagnostic only, no rendering changes. Remove Enhanced and any old probe, install only 00-NFSRivals-Temporal-Probe.addon64. ReShade full addon support 6.7.3. F8 while stationary, wait a few seconds, then F8 while driving around traffic. Exit and send the probe log and ReShade.log.

v0.1 captured 256x256 shadow matrices. v0.2 filters geometry by large widescreen viewport and matching depth target, logs the viewport, and samples current view/projection and available world constants. It captures 8 frames at a time, with at most 10 staged CB readbacks per frame, which may briefly stutter. It also records the known native velocity/AO pass constants when encountered. No DLAA integration, and no claim of confirmed object history or jitter.
