"""Build-time, source-only derivative of RenoDX e691f0d015c06cb155d6892773a938a2e4458b33.
RenoDX Copyright Carlos Lopez Jr; Black Flag Resynced addon Copyright Musa Haji.
SPDX-License-Identifier: MIT. Keep upstream LICENSE alongside the resulting binary.
"""
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])
game = root / "src/games/asscreedblackflagresynced"

def replace_once(s, old, new):
    if s.count(old) != 1:
        raise RuntimeError(f"Expected exactly one occurrence: {old[:120]!r}")
    return s.replace(old, new)

# Retain native game's SDR/HDR tonemap curves and UI/video pipeline.
keep = {
    "SDR_CS_LUT_0x1DDC7CF4.cs_6_0.hlsl",
    "HDR_CS_LUT_0xB324B16F.cs_6_0.hlsl",
    "PS_LocalToneMappingApply_0xAAAF4B88.ps_6_0.hlsl",
    "PS_HDRLightingApply_0x0C178D3A.ps_6_0.hlsl",
}
for p in game.rglob("*.hlsl"):
    if p.name not in keep:
        p.unlink()
assert {p.name for p in game.rglob("*.hlsl")} == keep

p = game / "shared.h"
s = p.read_text()
s = replace_once(s, "  float custom_bloom;", """  float custom_bloom;
  float custom_exposure;
  float custom_ca;
  float custom_vignette;
  float padding0;
  float padding1;
  float padding2;""")
s = replace_once(s, "#define CUSTOM_BLOOM shader_injection.custom_bloom", """#define CUSTOM_BLOOM shader_injection.custom_bloom
#define RENODX_TONE_MAP_EXPOSURE shader_injection.custom_exposure""")
p.write_text(s)

p = game / "PS_HDRLightingApply_0x0C178D3A.ps_6_0.hlsl"
s = p.read_text()
old = "  _20 = t0_space2.SampleLevel(s0_space99, float2(TEXCOORD.x, TEXCOORD.y), 0.0f);"
s = replace_once(s, old, old + """
  // Guarded radial dispersion: retain the native center sample and only
  // apply small finite chromatic residuals. Never replace entire channels
  // from a neighbor (invalid pixels / packed regions caused green bands).
  [branch]
  if (shader_injection.custom_ca > 0.f) {
    uint width, height;
    t0_space2.GetDimensions(width, height);
    float2 uv = TEXCOORD.xy;
    float3 center = _20.rgb;
    if (width > 4 && height > 4 && all(isfinite(center)) &&
        all(center >= 0.f) && all(uv > 0.f) && all(uv < 1.f)) {
      float2 texel = 1.f / float2(width, height);
      float2 radial = uv * 2.f - 1.f;
      float radius_squared = saturate(dot(radial, radial) * 0.5f);
      float2 border = min(uv, 1.f - uv);
      float edge_fade = smoothstep(2.f, 6.f, min(border.x / texel.x, border.y / texel.y));
      float2 offset = radial * radius_squared * (1.5f * saturate(shader_injection.custom_ca)) * texel * edge_fade;
      float3 plus = t0_space2.SampleLevel(s0_space99, uv + offset, 0.f).rgb;
      float3 minus = t0_space2.SampleLevel(s0_space99, uv - offset, 0.f).rgb;
      if (all(isfinite(plus)) && all(isfinite(minus)) &&
          all(plus >= 0.f) && all(minus >= 0.f)) {
        float local_peak = max(max(center.r, max(center.g, center.b)), 0.0001f);
        float3 diff_plus = abs(plus - center);
        float3 diff_minus = abs(minus - center);
        float disparity = max(max(diff_plus.r, max(diff_plus.g, diff_plus.b)),
                              max(diff_minus.r, max(diff_minus.g, diff_minus.b))) / local_peak;
        // Fade the effect at geometry/disocclusion and strong contrast edges.
        float confidence = 1.f - smoothstep(0.20f, 0.75f, disparity);
        float3 delta = float3(plus.r - center.r, 0.f, minus.b - center.b);
        // Bound both channel changes even if a bad sample is finite. At most
        // 20% of a channel plus a tiny local-luminance allowance, not a full
        // replacement with a zero/invalid neighbor. This also stays HDR-safe.
        float3 budget = center * 0.20f + local_peak * 0.01f;
        _20.rgb = max(0.f, center + clamp(delta, -budget, budget) * confidence);
      }
    }
  }

""")
s = replace_once(s, "  if (!(cb0_space2_000x == 0.0f)) {", """  // 0% disables the native vignette, 100% preserves the exact exponent,
  // above 100% adds a modest exponent even when vanilla has no vignette.
  float vignette_exponent = cb0_space2_000x * min(1.f, shader_injection.custom_vignette)
      + 2.f * max(0.f, shader_injection.custom_vignette - 1.f);
  if (vignette_exponent != 0.f) {""")
s = replace_once(s, "* cb0_space2_000x);", "* vignette_exponent);")
p.write_text(s)

# Reuse the original settings and grading implementation, while scoping
# configuration to our addon and removing HDR/tonemap/UI replacement options.
p = game / "addon.cpp"
original = p.read_text()
blocks = re.findall(r"    new renodx::utils::settings::Setting\{\n.*?\n    \},", original, re.S)
retained = []
for b in blocks:
    m = re.search(r'\.key = "([^"]+)"', b)
    if m and (m[1].startswith(("ColorGrade", "LocalExposure")) or m[1] in ("ColorFilterStrength", "FxBloom")):
        retained.append(b)
assert len(retained) == 12, [re.search(r'\.key = "([^"]+)"', b)[1] for b in retained]

def slider(key, field, default, maximum, section, label, tooltip):
    return f"""    new renodx::utils::settings::Setting{{
        .key = "{key}",
        .binding = &shader_injection.{field},
        .default_value = {default}.f,
        .label = "{label}",
        .section = "{section}",
        .tooltip = "{tooltip}",
        .max = {maximum}.f,
        .parse = [](float value) {{ return value * 0.01f; }},
    }},"""

new = [
    """    new renodx::utils::settings::Setting{
        .key = "GradeEnabled",
        .binding = &shader_injection.tone_map_type,
        .value_type = renodx::utils::settings::SettingValueType::INTEGER,
        .default_value = 0.f,
        .label = "RenoDX grading",
        .section = "Color Grading",
        .tooltip = "Uses the RenoDX grade on the native scene LUT; keeps the original SDR/HDR tone mapper.",
        .labels = {"Off", "On"},
    },""",
    slider("ColorGradeExposure", "custom_exposure", 100, 200, "Color Grading", "Exposure (%)", "Scene-linear exposure before the native tone map."),
    *retained,
    slider("FxVignette", "custom_vignette", 100, 200, "Effects", "Native Vignette (%)", "0 = off, 100 = native, above 100 strengthens."),
    slider("FxChromaticAberration", "custom_ca", 0, 100, "Effects", "Chromatic Aberration (%)", "Guarded radial dispersion with contrast rejection and bounded channel changes. 0 = off."),
    """    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "Neutral / native",
        .section = "Options",
        .on_change = []() { renodx::utils::settings::ResetSettings(); },
    },""",
    """    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "Clear Caribbean (starting preset)",
        .section = "Options",
        .on_change = []() {
          renodx::utils::settings::ResetSettings();
          renodx::utils::settings::UpdateSettings({
              {"GradeEnabled", 1.f},
              {"ColorGradeCoolness", 50.f},
              {"ColorFilterStrength", 70.f},
              {"FxBloom", 70.f},
          });
        },
    },"""
]
# The original native filter strength expression runs independently from
# grade enable. Preserve it as a separate slider (do not hide when grade off).
new = [b.replace("        .is_enabled = []() { return shader_injection.tone_map_type != 0; },\n", "")
       if '"ColorFilterStrength"' in b or '"ColorGradeExposure"' in b else b for b in new]

p.write_text("""/*
 * Copyright (C) 2026 Musa Haji
 * RenoDX-derived Black Flag Resynced grading port.
 * SPDX-License-Identifier: MIT
 */
#define ImTextureID ImU64
#define DEBUG_LEVEL_0
#include <deps/imgui/imgui.h>
#include <include/reshade.hpp>
#include <embed/shaders.h>
#include "../../mods/shader.hpp"
#include "../../utils/settings.hpp"
#include "shared.h"

namespace {
ShaderInjectData shader_injection{};
renodx::mods::shader::CustomShaders custom_shaders = {__ALL_CUSTOM_SHADERS};
renodx::utils::settings::Settings settings = {
""" + "\n".join(new) + """
};

void OnPresetOff() { renodx::utils::settings::ResetSettings(); }
bool initialized = false;
}

extern "C" __declspec(dllexport) constexpr const char* NAME = "Black Flag Color and Effects";
extern "C" __declspec(dllexport) constexpr const char* DESCRIPTION =
    "RenoDX-derived color grading, bloom, native vignette and scene CA; native tone mapper retained.";

BOOL APIENTRY DllMain(HMODULE h_module, DWORD fdw_reason, LPVOID lpv_reserved) {
  switch (fdw_reason) {
    case DLL_PROCESS_ATTACH:
      if (!reshade::register_addon(h_module)) return FALSE;
      if (!initialized) {
        renodx::mods::shader::expected_constant_buffer_space = 50;
        renodx::mods::shader::expected_constant_buffer_index = 13;
        renodx::mods::shader::force_pipeline_cloning = true;
        renodx::utils::settings::global_name = "blackflag-atmosphere-color";
        initialized = true;
      }
      break;
    case DLL_PROCESS_DETACH:
      reshade::unregister_addon(h_module);
      break;
  }
  renodx::utils::settings::Use(fdw_reason, &settings, &OnPresetOff);
  renodx::mods::shader::Use(fdw_reason, custom_shaders, &shader_injection);
  return TRUE;
}
""", encoding="utf-8")
print("Port prepared: native LUTs, scene composition and local exposure; no UI/HDR curve replacements.")
