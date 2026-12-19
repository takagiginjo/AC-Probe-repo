FC 27 DX12 Probe (experimental, diagnostic only)
1. Install ReShade with add-on support for DirectX 12 and put FC27-Probe.addon64 next to FC27.exe.
2. Start an offline match with DLAA enabled. Open ReShade, Add-ons > FC27 DX12 Probe, then click Capture next frame.
3. Wait for the capture confirmation and find the FC27-Probe-... folder next to FC27.exe. Zip that folder and send it back.
4. Remove FC27-Probe.addon64 after capture.

The probe records a limited shader cache and one command trace. It does not modify game rendering or provide VMB; resource bindings are not captured and a more detailed capture may still be needed. Shader compilation occurring before the add-on loads is not captured. The shader cache is capped at 128 MiB and may omit pipelines. It may briefly stall when writing the capture. Keep the existing upscaler add-on installed separately; their compatibility is not yet tested.
