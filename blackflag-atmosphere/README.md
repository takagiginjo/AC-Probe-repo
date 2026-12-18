# Black Flag Resynced – Atmosphere v0.1 EXP

For the 1.0.9 DX12 PC game with ReShade 6.8 full add-on support. A proof of concept: native scattering strength and native LUT temperature, with the original motion blur and other post-processing untouched. No ReShade FX files and no modified FORGE archives. No captured Ubisoft shaders are distributed: matching shaders are disassembled and edited in memory using Microsoft's DXC, then validated and used to create separate compute pipeline variants. The unmodified pipeline stays available on failure and on reset.

## Install
Remove the old 00-ACBlackFlagResynced-DX12-Probe.addon64. Copy the addon64 and BlackFlagAtmosphere-DXC directory (with its Microsoft DXC runtime DLLs) beside the game executable. ReShade must be the full add-on version. Do not copy the DXC DLLs directly into the game directory.

Open ReShade's Add-ons tab and locate Black Flag Atmosphere. Start with the experiment disabled, load the save, then enable it and test fog 75% and temperature -25. Fog ranges 0–200%, plus 100% native; temperature -100 to +100, 0 native. Steps are 25 to minimize variant creation and GPU resource costs. Temperature changes apply on the game's next native LUT dispatch, so might not appear instantly. Save settings if satisfied. Restore vanilla disables replacement; delete the addon64 to uninstall.

## Diagnostics
Send BlackFlagAtmosphere.log and screenshots with enabled/disabled at the same location. Native shader matches, generated variants and active binds are logged. Zero variants or no active binds means the mod has not actually modified rendering. DXC assembly/validation or PSO creation may fail on the game's shader or driver; in that case the corresponding setting falls back to vanilla. No guarantee of all haze being affected (sky aerial perspective is a separate system). No gameplay validation yet. Initial defaults are suggestions, not a calibrated color profile.
