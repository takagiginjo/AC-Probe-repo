#include <windows.h>
#include <wrl/client.h>
#include <dxcapi.h>
#include <imgui.h>
#include <reshade.hpp>
#include <atomic>
#include <array>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <string>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <cstdlib>

using namespace reshade::api;
using Microsoft::WRL::ComPtr;
extern "C" __declspec(dllexport) const char *NAME = "Black Flag Resynced Atmosphere";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "Native fog, vector motion blur, contact shadows, GTAO and CAS for Black Flag Resynced 1.0.9.";

namespace {
constexpr uint64_t fog_hash = 0x4bf37c2ae27a46d7ull;
constexpr uint64_t mb_hash_a = 0x4b1c2a2ee6a74632ull, mb_hash_b = 0x61554001957af629ull;
constexpr uint64_t shadow_hash = 0xbdcd2e89fad9f930ull;
constexpr uint64_t gtao_hash_a = 0x6d87ff503cc5b599ull, gtao_hash_b = 0xc10abb39eb70a2caull;
constexpr uint64_t gtao_render_hash_a = 0x6892e5355f0387e9ull, gtao_render_hash_b = 0xd6e73a7d78d4e37dull;
constexpr uint64_t cas_hash = 0x95dca1c53efa3285ull;
constexpr int steps = 9, native_step = 4;
enum class Kind { fog, mb, shadow, gtao, cas, gtao_render };
constexpr int setting_count = 5, kind_count = 6;
constexpr int ao_radius_values[] = {50,75,100,125,150,175,200};
constexpr int ao_step_values[] = {4,6,8,12};
constexpr const char* ao_quality_names[] = {"Performance", "Native", "High", "Ultra"};
constexpr int radius_count = 7, quality_count = 4;
constexpr int native_radius = 2, native_quality = 1;
constexpr int render_base_slots = radius_count * quality_count;
constexpr int falloff_count = 4;
constexpr int falloff_values[] = {0,50,75,100}; // 0 = follow radius
constexpr int render_material_slots = render_base_slots * 3;
constexpr int render_slots = render_material_slots * falloff_count;
constexpr int blur_slots = steps * steps;
constexpr int alternate_modes = 7, shadow_modes = 12, shadow_slots = steps * shadow_modes;
constexpr int near_ao_values[] = {0,25,50,100};
constexpr int near_ao_count = 4, gtao_slots = steps * near_ao_count;
constexpr int max_slots = render_slots > shadow_slots ? render_slots : shadow_slots;
static_assert(max_slots >= render_slots && max_slots >= gtao_slots);
constexpr const char *shadow_mode_names[] = {
    "Native material selection",
    "Alternate: material class 0", "Alternate: material class 1", "Alternate: material class 2",
    "Alternate: material class 3", "Alternate: material class 4", "Alternate: all eligible materials",
    "Enable excluded receivers: class 0", "Enable excluded receivers: class 1",
    "Enable excluded receivers: class 2", "Enable excluded receivers: class 3",
    "Enable excluded receivers: class 4"
};
constexpr int percentages[setting_count][steps] = {
    {0,25,50,75,100,125,150,175,200},
    {0,25,50,75,100,150,200,250,300},
    {0,25,50,75,100,125,150,175,200},
    {0,25,50,75,100,125,150,175,200},
    {0,25,50,75,100,100,100,100,100}
};
int max_step(Kind k) { return k == Kind::cas ? native_step : steps-1; }
int native_slot(Kind k) {
    if (k == Kind::mb) return native_step * steps + native_step;
    if (k == Kind::gtao_render) return native_radius * quality_count + native_quality;
    return native_step;
}
int slot_count(Kind k) {
    if (k == Kind::mb) return blur_slots;
    if (k == Kind::shadow) return shadow_slots;
    if (k == Kind::gtao) return gtao_slots;
    if (k == Kind::gtao_render) return render_slots;
    return max_step(k)+1;
}
constexpr const char *names[] = {"Fog", "Native vector blur", "Contact shadows", "Native GTAO", "Native CAS sharpening", "GTAO generator"};
constexpr const wchar_t *keys[] = {L"FogPercent",L"MotionBlurPercent",L"ContactShadowPercent",L"GTAOPercent",L"SharpenPercent"};
int index(Kind k) { return static_cast<int>(k); }
struct Variants {
    Kind kind;
    std::array<pipeline, max_slots> p{};
};
std::mutex state_mutex, log_mutex, dxc_mutex;
std::unordered_map<uint64_t, Variants> variants;
std::atomic<int> selected[setting_count] = {3,6,4,4,4};
std::atomic<int> ao_radius{native_radius}, ao_quality{native_quality}, ao_material{0}, ao_falloff{0};
std::atomic<int> object_blur{6}, shadow_mode{0}, near_ao{0};
std::atomic<bool> enabled{false};
std::atomic<unsigned> matches[kind_count]{}, ready_count[kind_count]{}, binds_count[kind_count]{};
thread_local bool internal = false;
std::wstring folder, ini;
FILE *logfile = nullptr;
HMODULE compiler_module = nullptr, validator_module = nullptr;
using CreateProc = HRESULT (WINAPI *)(REFCLSID, REFIID, LPVOID *);
CreateProc create_dxc = nullptr;

void log(const char *where, const char *message = "") {
    std::lock_guard<std::mutex> lock(log_mutex);
    if (logfile) { fprintf(logfile, "%s %s\n", where, message); fflush(logfile); }
}
uint64_t hash(const void *p, size_t n) {
    uint64_t h = 14695981039346656037ull;
    auto b = static_cast<const unsigned char *>(p);
    while (n--) { h ^= *b++; h *= 1099511628211ull; }
    return h;
}
struct InternalScope {
    bool prior = internal;
    InternalScope() { internal = true; }
    ~InternalScope() { internal = prior; }
};
bool ensure_dxc() {
    if (create_dxc) return true;
    if (compiler_module) return false;
    const auto prefix = folder + L"BlackFlagAtmosphere-DXC\\";
    const DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
    validator_module = LoadLibraryExW((prefix + L"dxil.dll").c_str(), nullptr, flags);
    compiler_module = LoadLibraryExW((prefix + L"dxcompiler.dll").c_str(), nullptr, flags);
    if (!compiler_module || !validator_module) { log("DXC", "Missing packaged DXC or DXIL DLL; native pipelines retained"); return false; }
    create_dxc = reinterpret_cast<CreateProc>(GetProcAddress(compiler_module, "DxcCreateInstance"));
    if (!create_dxc) log("DXC", "Missing DxcCreateInstance");
    return create_dxc != nullptr;
}
template <typename T>
bool create(REFCLSID cls, ComPtr<T> &ptr) {
    return create_dxc && SUCCEEDED(create_dxc(cls, __uuidof(T), reinterpret_cast<void **>(ptr.ReleaseAndGetAddressOf())));
}
bool dxresult(IDxcOperationResult *result, ComPtr<IDxcBlob> &out, const char *label) {
    HRESULT status = E_FAIL;
    if (!result || FAILED(result->GetStatus(&status)) || FAILED(status)) {
        ComPtr<IDxcBlobEncoding> error;
        if (result && SUCCEEDED(result->GetErrorBuffer(&error)) && error && error->GetBufferPointer()) {
            std::string message(static_cast<const char *>(error->GetBufferPointer()), error->GetBufferSize());
            log(label, message.c_str());
        } else log(label, "DXC operation failed");
        return false;
    }
    return SUCCEEDED(result->GetResult(&out)) && out && out->GetBufferSize() > 0;
}
bool once(std::string &s, const std::string &from, const std::string &to) {
    size_t pos = s.find(from);
    if (pos == std::string::npos || s.find(from, pos + from.size()) != std::string::npos) return false;
    s.replace(pos, from.size(), to);
    return true;
}
// LLVM float literals: use the exact binary32 value expressed as binary64 hex.
std::string hex_float(float x) {
    double d = static_cast<double>(x);
    uint64_t bits = 0;
    memcpy(&bits, &d, sizeof(bits));
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(bits));
    return buf;
}
bool patch_gtao_render(int slot, std::string &ir) {
    if (slot < 0 || slot >= render_slots ||
        ir.find("GTAORender_cbuffer") == std::string::npos) return false;
    const int falloff_mode = slot / render_material_slots;
    slot %= render_material_slots;
    const int material_mode = slot / render_base_slots;
    if (falloff_mode && material_mode) return false;
    slot %= render_base_slots;
    const int radius_idx = slot / quality_count;
    const int quality_idx = slot % quality_count;
    const float radius = ao_radius_values[radius_idx] / 100.0f;
    const int samples = ao_step_values[quality_idx];
    const float falloff = falloff_mode == 0 ? radius : falloff_values[falloff_mode] / 100.0f;
    // Four native slices, two sides per slice. Only change radial sample
    // count and spacing, so every preset reaches the same scaled radius.
    // Two captured generator variants differ in numeric SSA names.
    // Native projected-radius clamping precedes the chosen scale. Bounds checks,
    // depth/normal decode, direction jitter and final packing are preserved.
    // Scaling falloff start and inverse slope together preserves attenuation
    // as a function of normalized distance.
    if (ir.find("%165 = fmul fast float %164, 0x3FC5555560000000") != std::string::npos) {
        if (material_mode) {
            // Captured variant A: full-resolution normal alpha is the native material index.
            // Compare receiver and each bounded half-resolution depth tap. Scale only
            // positive horizon increments, never the existing accumulated horizon.
            auto tap = [&](const char *tag, const char *x, const char *y, const char *base, const char *candidate, const char *out) {
                const std::string p = std::string("%acbf_") + tag;
                const std::string old = std::string(out) + " = call float @dx.op.binary.f32(i32 35, float " + base + ", float " + candidate + ")";
                std::string code = p+"_x = shl i32 "+x+", 1\n  "+p+"_y = shl i32 "+y+", 1\n  ";
                code += p+"_tex = call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %2, i32 0, i32 "+p+"_x, i32 "+p+"_y, i32 undef, i32 undef, i32 undef, i32 undef)\n  ";
                code += p+"_alpha = extractvalue %dx.types.ResRet.f32 "+p+"_tex, 3\n  ";
                code += p+"_center = extractvalue %dx.types.ResRet.f32 %23, 3\n  ";
                code += p+"_same = fcmp oeq float "+p+"_alpha, "+p+"_center\n  ";
                code += p+"_gain = select i1 "+p+"_same, float "+hex_float(material_mode == 2 ? 1.25f : 1.0f)+", float 5.000000e-01\n  ";
                code += p+"_delta = fsub fast float "+candidate+", "+base+"\n  ";
                code += p+"_scaled = fmul fast float "+p+"_delta, "+p+"_gain\n  ";
                code += p+"_horizon = fadd fast float "+base+", "+p+"_scaled\n  ";
                code += std::string(out)+" = call float @dx.op.binary.f32(i32 35, float "+base+", float "+p+"_horizon)";
                return once(ir, old, code);
            };
            if (!tap("ma","%232","%233","%210","%281","%282") ||
                !tap("mb","%224","%225","%211","%325","%326")) return false;
        }
        return once(ir, "%165 = fmul fast float %164, 0x3FC5555560000000",
            "%165 = fmul fast float %164, " + hex_float(radius / samples)) &&
            once(ir, "%330 = icmp eq i32 %329, 6",
            "%330 = icmp eq i32 %329, " + std::to_string(samples)) &&
            once(ir, "%277 = fsub fast float %272, %276",
            "%acbf_ao_start_a = fmul fast float %276, " + hex_float(falloff) +
            "\n  %277 = fsub fast float %272, %acbf_ao_start_a") &&
            once(ir, "%321 = fsub fast float %316, %320",
            "%acbf_ao_start_b = fmul fast float %320, " + hex_float(falloff) +
            "\n  %321 = fsub fast float %316, %acbf_ao_start_b") &&
            once(ir, "%278 = fmul fast float %277, %155",
            "%acbf_ao_slope = fmul fast float %155, " + hex_float(1.0f/falloff) +
            "\n  %278 = fmul fast float %277, %acbf_ao_slope") &&
            once(ir, "%322 = fmul fast float %321, %155",
            "%acbf_ao_slope_b = fmul fast float %155, " + hex_float(1.0f/falloff) +
            "\n  %322 = fmul fast float %321, %acbf_ao_slope_b");
    }
    if (material_mode) return false; // variant B not captured; retain baseline variants
    return once(ir, "%173 = fmul fast float %172, 0x3FC5555560000000",
        "%173 = fmul fast float %172, " + hex_float(radius / samples)) &&
        once(ir, "%338 = icmp eq i32 %337, 6",
        "%338 = icmp eq i32 %337, " + std::to_string(samples)) &&
        once(ir, "%285 = fsub fast float %280, %284",
        "%acbf_ao_start_a = fmul fast float %284, " + hex_float(falloff) +
        "\n  %285 = fsub fast float %280, %acbf_ao_start_a") &&
        once(ir, "%329 = fsub fast float %324, %328",
        "%acbf_ao_start_b = fmul fast float %328, " + hex_float(falloff) +
        "\n  %329 = fsub fast float %324, %acbf_ao_start_b") &&
        once(ir, "%286 = fmul fast float %285, %163",
        "%acbf_ao_slope = fmul fast float %163, " + hex_float(1.0f/falloff) +
        "\n  %286 = fmul fast float %285, %acbf_ao_slope") &&
        once(ir, "%330 = fmul fast float %329, %163",
        "%acbf_ao_slope_b = fmul fast float %163, " + hex_float(1.0f/falloff) +
        "\n  %330 = fmul fast float %329, %acbf_ao_slope_b");
}
bool patch(Kind kind, int step, std::string &ir) {
    if (kind == Kind::gtao_render) return patch_gtao_render(step, ir);
    if (kind == Kind::fog) {
        if (ir.find("@CS_IntegrateScattering(") == std::string::npos) return false;
        // Scale the extinction exponent, which influences both transmittance and
        // integrated in-scattering. Preserve the other physical parameters.
        constexpr const char *old = "0xBFE7154760000000";
        const uint64_t bits = 0xBFE7154760000000ull;
        double original;
        memcpy(&original, &bits, sizeof(original));
        const float scale = static_cast<float>(step) / native_step;
        return once(ir, old, hex_float(static_cast<float>(original) * scale));
    }
    if (kind == Kind::mb) {
        if (step < 0 || step >= blur_slots || ir.find("@CS_CalculateBlurParams(") == std::string::npos) return false;
        const float cam = percentages[index(kind)][step / steps] / 100.0f;
        const float obj = percentages[index(kind)][step % steps] / 100.0f;
        // Equal gains use the identical v0.4 path, including native shutter.
        if (cam == obj) return once(ir, "%303 = fmul fast float %271, %302",
            "%acbf_mb_gain = fmul fast float %302, " + hex_float(cam) +
            "\n  %303 = fmul fast float %271, %acbf_mb_gain") &&
            once(ir, "%304 = fmul fast float %272, %302",
            "%304 = fmul fast float %272, %acbf_mb_gain");
        // Do not re-add separately scaled vectors: a tracked player's
        // object/camera cancellation must remain intact. Native residual
        // magnitude classification %288 is already saturated. Unlike %297
        // it does not suppress object classification at high total speed.
        // The alternative reprojection branch is camera-only.
        // Scale only the native combined vector, preserving its direction
        // and exactly stationary pixels regardless of unequal user gains.
        return once(ir, "%303 = fmul fast float %271, %302",
            "%acbf_object_weight = select i1 %117, float %288, float 0.000000e+00\n  "
            "%acbf_weighted_delta = fmul fast float %acbf_object_weight, " + hex_float(obj-cam) + "\n  "
            "%acbf_user_gain = fadd fast float %acbf_weighted_delta, " + hex_float(cam) + "\n  "
            "%acbf_mb_gain = fmul fast float %302, %acbf_user_gain\n  "
            "%303 = fmul fast float %271, %acbf_mb_gain") &&
            once(ir, "%304 = fmul fast float %272, %302", "%304 = fmul fast float %272, %acbf_mb_gain");
    }
    const int strength_step = (kind == Kind::shadow || kind == Kind::gtao) ? step % steps : step;
    const float strength = percentages[index(kind)][strength_step] / 100.0f;
    if (kind == Kind::shadow) {
        if (ir.find("@CS_ScreenSpaceShadowBend(") == std::string::npos) return false;
        const int mode = step / steps;
        if (mode < 0 || mode >= shadow_modes) return false;
        // Material flag 0x10 chooses an alternative pair of generation
        // constants. Keep original eligibility, material decoding, light
        // facing, bounds and output packing. This is not proven cinematic.
        if (mode >= alternate_modes) {
            // Only remove the material-specific receiver exclusion for the
            // selected class. Keep the original facing / transmission test,
            // screen bounds, native depth sampling and all other materials.
            // No claim yet that these classes correspond to clothing.
            if (!once(ir, "%358 = icmp ne i32 %308, 0",
                "%acbf_native_exclusion = icmp ne i32 %308, 0\n  "
                "%acbf_other_receiver = icmp ne i32 %306, " + std::to_string(mode-alternate_modes) +
                "\n  %358 = and i1 %acbf_native_exclusion, %acbf_other_receiver")) return false;
        } else if (mode != 0) {
            std::string select_mode = "%acbf_shadow_default = icmp eq i32 %364, 0\n  ";
            if (mode == alternate_modes-1) {
                select_mode += "%365 = icmp ne i32 0, 0";
            } else {
                select_mode += "%acbf_shadow_other_class = icmp ne i32 %306, " + std::to_string(mode-1) +
                    "\n  %365 = and i1 %acbf_shadow_default, %acbf_shadow_other_class";
            }
            if (!once(ir, "%365 = icmp eq i32 %364, 0", select_mode)) return false;
            // For newly forced pixels, reject invalid alternate radius
            // and strength. Leave originally flagged materials unchanged.
            if (!once(ir, "%369 = extractvalue %dx.types.CBufRet.f32 %367, 2",
                "%369 = extractvalue %dx.types.CBufRet.f32 %367, 2\n  "
                "%acbf_shadow_positive = fcmp ogt float %368, 0.000000e+00\n  "
                "%acbf_shadow_bounded = fcmp olt float %368, 1.000000e+10\n  "
                "%acbf_shadow_gain_low = fcmp oge float %369, 0.000000e+00\n  "
                "%acbf_shadow_gain_high = fcmp ole float %369, 1.000000e+00\n  "
                "%acbf_shadow_range_ok = and i1 %acbf_shadow_positive, %acbf_shadow_bounded\n  "
                "%acbf_shadow_gain_ok = and i1 %acbf_shadow_gain_low, %acbf_shadow_gain_high\n  "
                "%acbf_shadow_valid = and i1 %acbf_shadow_range_ok, %acbf_shadow_gain_ok\n  "
                "%acbf_shadow_already = xor i1 %acbf_shadow_default, true\n  "
                "%acbf_shadow_use = or i1 %acbf_shadow_already, %acbf_shadow_valid\n  "
                "%acbf_shadow_range = select i1 %acbf_shadow_use, float %368, float %16\n  "
                "%acbf_shadow_gain = select i1 %acbf_shadow_use, float %369, float %18") ||
                !once(ir, "%371 = phi float [ %368, %366 ], [ %16, %363 ]",
                    "%371 = phi float [ %acbf_shadow_range, %366 ], [ %16, %363 ]") ||
                !once(ir, "%372 = phi float [ %369, %366 ], [ %18, %363 ]",
                    "%372 = phi float [ %acbf_shadow_gain, %366 ], [ %18, %363 ]")) return false;
        }
        if (strength == 1.0f) return true;
        // Adjust only the new screen-space visibility contribution, preserving
        // previously accumulated shadows and all other output channels.
        return once(ir, "%2126 = call float @dx.op.binary.f32(i32 36, float %2120, float %2123)",
            "%acbf_occ = fsub fast float 1.000000e+00, %2120\n  "
            "%acbf_occ_scaled = fmul fast float %acbf_occ, " + hex_float(strength) +
            "\n  %acbf_visibility = fsub fast float 1.000000e+00, %acbf_occ_scaled\n  "
            "%acbf_visibility_clamped = call float @dx.op.unary.f32(i32 7, float %acbf_visibility)\n  "
            "%2126 = call float @dx.op.binary.f32(i32 36, float %acbf_visibility_clamped, float %2123)");
    }
    if (kind == Kind::gtao) {
        // Both final vertical GTAO filters write a normalized visibility
        // texture; their invalid/background pixels use exactly 1 (unoccluded).
        // Keep both filter stages, depth/normal weighting and ray generation.
        // <=100% interpolate toward unoccluded; >100% interpolate toward
        // squared visibility. This avoids crushing values via subtractive gain.
        if (ir.find("GTAOSpatialFilterVertical_cbuffer") == std::string::npos) return false;
        const std::string value = ir.find("float %321, float %321, float %321, float %321") != std::string::npos ? "%321" : "%193";
        const std::string old = "call void @dx.op.textureStore.f32(i32 67, %dx.types.Handle %1, i32 %4, i32 %5, i32 undef, float " + value + ", float " + value + ", float " + value + ", float " + value + ", i8 15)";
        std::string edit;
        if (strength <= 1.0f) {
            edit = "%acbf_gtao_dark = fsub fast float 1.000000e+00, " + value + "\n  "
                "%acbf_gtao_scaled = fmul fast float %acbf_gtao_dark, " + hex_float(strength) + "\n  "
                "%acbf_gtao_final = fsub fast float 1.000000e+00, %acbf_gtao_scaled\n  ";
        } else {
            edit = "%acbf_gtao_squared = fmul fast float " + value + ", " + value + "\n  "
                "%acbf_gtao_delta = fsub fast float %acbf_gtao_squared, " + value + "\n  "
                "%acbf_gtao_scaled = fmul fast float %acbf_gtao_delta, " + hex_float(strength-1.0f) + "\n  "
                "%acbf_gtao_final = fadd fast float " + value + ", %acbf_gtao_scaled\n  ";
        }
        const int foreground_index = step / steps;
        if (foreground_index < 0 || foreground_index >= near_ao_count) return false;
        std::string result = "%acbf_gtao_final";
        if (foreground_index != 0) {
            // Both vertical filters decode packed center linear-view depth
            // in %8. Add ambient-visibility detail only in the foreground,
            // not direct sunlight and not a blanket screen contrast filter.
            // Extra gain fades smoothly between 3 and 12 native depth units.
            // Invalid/unoccluded pixels (visibility 1) remain unoccluded.
            edit += "%acbf_foreground_depth = call float @dx.op.unary.f32(i32 6, float %8)\n  "
                "%acbf_foreground_remain = fsub fast float 1.200000e+01, %acbf_foreground_depth\n  "
                "%acbf_foreground_linear = fmul fast float %acbf_foreground_remain, " + hex_float(1.0f/9.0f) + "\n  "
                "%acbf_foreground_t = call float @dx.op.unary.f32(i32 7, float %acbf_foreground_linear)\n  "
                "%acbf_foreground_t2 = fmul fast float %acbf_foreground_t, %acbf_foreground_t\n  "
                "%acbf_foreground_2t = fmul fast float %acbf_foreground_t, 2.000000e+00\n  "
                "%acbf_foreground_curve = fsub fast float 3.000000e+00, %acbf_foreground_2t\n  "
                "%acbf_foreground_weight = fmul fast float %acbf_foreground_t2, %acbf_foreground_curve\n  "
                "%acbf_foreground_gain = fmul fast float %acbf_foreground_weight, " + hex_float(near_ao_values[foreground_index]/100.0f) + "\n  "
                "%acbf_foreground_squared = fmul fast float %acbf_gtao_final, %acbf_gtao_final\n  "
                "%acbf_foreground_delta = fsub fast float %acbf_foreground_squared, %acbf_gtao_final\n  "
                "%acbf_foreground_scaled = fmul fast float %acbf_foreground_gain, %acbf_foreground_delta\n  "
                "%acbf_foreground_sum = fadd fast float %acbf_gtao_final, %acbf_foreground_scaled\n  "
                "%acbf_foreground_final = call float @dx.op.unary.f32(i32 7, float %acbf_foreground_sum)\n  ";
            result = "%acbf_foreground_final";
        }
        return once(ir, old, edit + "call void @dx.op.textureStore.f32(i32 67, %dx.types.Handle %1, i32 %4, i32 %5, i32 undef, float " + result + ", float " + result + ", float " + result + ", float " + result + ", i8 15)");
    }
    if (kind == Kind::cas) {
        if (ir.find("ConstrastAdaptiveSharpenPass_cbuffer") == std::string::npos) return false;
        // Keep the native fullscreen draw, input resource, pixel coordinates
        // and alpha. At zero copy the exact center RGB sample; otherwise
        // attenuate the native CAS neighbor coefficient, not DLSS sharpening.
        if (step == 0) {
            return once(ir, "call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 0, float %98)", "call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 0, float %20)") &&
                   once(ir, "call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 1, float %99)", "call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 1, float %21)") &&
                   once(ir, "call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 2, float %100)", "call void @dx.op.storeOutput.f32(i32 5, i32 0, i32 0, i8 2, float %22)");
        }
        return once(ir, "%68 = fmul fast float %66, %67", "%acbf_cas_gain = fmul fast float %67, " + hex_float(strength) + "\n  %68 = fmul fast float %66, %acbf_cas_gain");
    }
    return false;
}
bool disassemble(const shader_desc &shader, std::string &ir) {
    if (!ensure_dxc()) return false;
    ComPtr<IDxcLibrary> library;
    ComPtr<IDxcCompiler> compiler;
    ComPtr<IDxcBlobEncoding> blob, text;
    if (!create(CLSID_DxcLibrary, library) || !create(CLSID_DxcCompiler, compiler) ||
        FAILED(library->CreateBlobWithEncodingOnHeapCopy(shader.code, static_cast<UINT32>(shader.code_size), 0, &blob)) ||
        FAILED(compiler->Disassemble(blob.Get(), &text)) || !text) {
        log("DXC", "Disassembly failed"); return false;
    }
    ir.assign(static_cast<const char *>(text->GetBufferPointer()), text->GetBufferSize());
    while (!ir.empty() && ir.back() == '\0') ir.pop_back();
    return true;
}
bool assemble(const std::string &ir, ComPtr<IDxcBlob> &blob) {
    ComPtr<IDxcLibrary> library;
    ComPtr<IDxcAssembler> assembler;
    ComPtr<IDxcValidator> validator;
    ComPtr<IDxcBlobEncoding> input;
    ComPtr<IDxcOperationResult> assembled, validated;
    ComPtr<IDxcBlob> raw;
    if (!create(CLSID_DxcLibrary, library) || !create(CLSID_DxcAssembler, assembler) ||
        !create(CLSID_DxcValidator, validator)) { log("DXC", "Assembler/validator unavailable"); return false; }
    if (FAILED(library->CreateBlobWithEncodingOnHeapCopy(ir.data(), static_cast<UINT32>(ir.size()), CP_UTF8, &input)) ||
        FAILED(assembler->AssembleToContainer(input.Get(), &assembled)) ||
        !dxresult(assembled.Get(), raw, "ASSEMBLY")) return false;
    if (FAILED(validator->Validate(raw.Get(), DxcValidatorFlags_InPlaceEdit, &validated)) ||
        !dxresult(validated.Get(), blob, "VALIDATION")) return false;
    return true;
}
void on_pipeline(device *d, pipeline_layout layout, uint32_t n, const pipeline_subobject *subs, pipeline original) {
    if (internal || !original.handle || !layout.handle || !d || d->get_api() != device_api::d3d12) return;
    for (uint32_t i = 0; i < n; ++i) {
        const bool compute = subs[i].type == pipeline_subobject_type::compute_shader;
        const bool pixel = subs[i].type == pipeline_subobject_type::pixel_shader;
        if ((!compute && !pixel) || !subs[i].data || subs[i].count != 1) continue;
        auto &shader = *static_cast<const shader_desc *>(subs[i].data);
        if (!shader.code || !shader.code_size) continue;
        // Byte size prefilter avoids hashing unrelated compute pipelines.
        if (pixel && shader.code_size != 4208) continue;
        if (compute && shader.code_size != 5024 && shader.code_size != 7824 && shader.code_size != 7860 && shader.code_size != 23204 && shader.code_size != 5120 && shader.code_size != 4416 && shader.code_size != 8656 && shader.code_size != 8968) continue;
        const uint64_t h = hash(shader.code, shader.code_size);
        Kind kind;
        if (h == fog_hash) kind = Kind::fog;
        else if (h == mb_hash_a || h == mb_hash_b) kind = Kind::mb;
        else if (h == shadow_hash) kind = Kind::shadow;
        else if (h == gtao_hash_a || h == gtao_hash_b) kind = Kind::gtao;
        else if (h == gtao_render_hash_a || h == gtao_render_hash_b) kind = Kind::gtao_render;
        else if (pixel && h == cas_hash) kind = Kind::cas;
        else continue;
        if ((kind == Kind::cas) != pixel) continue;
        const int k = index(kind);
        ++matches[k];
        log("MATCH", names[k]);
        Variants v{kind};
        v.p[native_slot(kind)] = original;
        std::string ir;
        InternalScope guard;
        {
            std::lock_guard<std::mutex> lock(dxc_mutex);
            if (!disassemble(shader, ir)) return;
        }
        for (int step = 0; step < slot_count(kind); ++step) {
            if (step == native_slot(kind)) continue;
            std::string edited = ir;
            if (!patch(kind, step, edited)) {
                if (kind == Kind::gtao_render) continue;
                log("PATCH", "Unexpected exact shader instruction layout; native retained"); break;
            }
            ComPtr<IDxcBlob> compiled;
            {
                std::lock_guard<std::mutex> lock(dxc_mutex);
                if (!assemble(edited, compiled)) continue;
            }
            shader_desc replacement = shader;
            replacement.code = compiled->GetBufferPointer();
            replacement.code_size = compiled->GetBufferSize();
            // Preserve all supplied subobjects, including fullscreen graphics state.
            std::vector<pipeline_subobject> clone(subs, subs+n);
            clone[i].data = &replacement;
            pipeline created{};
            if (d->create_pipeline(layout, n, clone.data(), &created) && created.handle) {
                v.p[step] = created;
                ++ready_count[k];
                char msg[64]; snprintf(msg, sizeof(msg), "%s step=%d", names[k], step);
                log("VARIANT READY", msg);
            } else {
                log("PIPELINE", "Variant creation failed; native retained for this step");
            }
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            variants.emplace(original.handle, v);
        }
        return;
    }
}
void on_bind(command_list *c, pipeline_stage stages, pipeline original) {
    if (internal || !enabled.load(std::memory_order_relaxed)) return;
    pipeline replacement{};
    Kind kind = Kind::fog;
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        const auto it = variants.find(original.handle);
        if (it == variants.end()) return;
        kind = it->second.kind;
        const auto required = kind == Kind::cas ? pipeline_stage::pixel_shader : pipeline_stage::compute_shader;
        if (!(static_cast<unsigned>(stages) & static_cast<unsigned>(required))) return;
        int step;
        if (kind == Kind::gtao_render) step = ao_falloff.load() * render_material_slots + (ao_falloff.load() ? 0 : ao_material.load()) * render_base_slots + ao_radius.load() * quality_count + ao_quality.load();
        else if (kind == Kind::mb) step = selected[index(kind)].load() * steps + object_blur.load();
        else if (kind == Kind::shadow) step = shadow_mode.load() * steps + selected[index(kind)].load();
        else if (kind == Kind::gtao) step = near_ao.load() * steps + selected[index(kind)].load();
        else step = selected[index(kind)].load();
        if (step < 0 || step >= slot_count(kind) || step == native_slot(kind)) return;
        replacement = it->second.p[step];
        if (!replacement.handle && kind == Kind::gtao_render) replacement = it->second.p[(step / render_material_slots) * render_material_slots + step % render_base_slots];
        if (!replacement.handle && kind == Kind::gtao_render) replacement = it->second.p[step % render_base_slots];
    }
    if (!replacement.handle || replacement.handle == original.handle) return;
    InternalScope guard;
    c->bind_pipeline(kind == Kind::cas ? pipeline_stage::all : pipeline_stage::all_compute, replacement);
    if (binds_count[index(kind)].fetch_add(1, std::memory_order_relaxed) == 0) log("ACTIVE", names[index(kind)]);
}
void on_destroy(device *d, pipeline original) {
    if (internal) return;
    Variants v{};
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto it = variants.find(original.handle);
        if (it == variants.end()) return;
        v = it->second;
        variants.erase(it);
    }
    InternalScope guard;
    for (int s = 0; s < slot_count(v.kind); ++s) if (s != native_slot(v.kind) && v.p[s].handle) d->destroy_pipeline(v.p[s]);
}
void save() {
    wchar_t buf[32];
    swprintf_s(buf, L"%d", enabled.load() ? 1 : 0);
    WritePrivateProfileStringW(L"Atmosphere", L"Enabled", buf, ini.c_str());
    for (int k = 0; k < setting_count; ++k) {
        swprintf_s(buf, L"%d", percentages[k][selected[k].load()]);
        WritePrivateProfileStringW(L"Atmosphere", keys[k], buf, ini.c_str());
    }
    swprintf_s(buf, L"%d", percentages[index(Kind::mb)][selected[index(Kind::mb)].load()]);
    WritePrivateProfileStringW(L"Atmosphere", L"CameraMotionBlurPercent", buf, ini.c_str());
    swprintf_s(buf, L"%d", percentages[index(Kind::mb)][object_blur.load()]);
    WritePrivateProfileStringW(L"Atmosphere", L"ObjectMotionBlurPercent", buf, ini.c_str());
    swprintf_s(buf, L"%d", near_ao_values[near_ao.load()]);
    WritePrivateProfileStringW(L"Atmosphere", L"GTAOForegroundDetailPercent", buf, ini.c_str());
    swprintf_s(buf, L"%d", shadow_mode.load());
    WritePrivateProfileStringW(L"Atmosphere", L"ContactShadowAlternateMode", buf, ini.c_str());
    swprintf_s(buf, L"%d", ao_radius_values[ao_radius.load()]);
    WritePrivateProfileStringW(L"Atmosphere", L"GTAORadiusPercent", buf, ini.c_str());
    swprintf_s(buf, L"%d", ao_step_values[ao_quality.load()]);
    WritePrivateProfileStringW(L"Atmosphere", L"GTAORadialSteps", buf, ini.c_str());
    swprintf_s(buf, L"%d", ao_material.load());
    WritePrivateProfileStringW(L"Atmosphere", L"GTAOMaterialMode", buf, ini.c_str());
    swprintf_s(buf, L"%d", ao_falloff.load());
    WritePrivateProfileStringW(L"Atmosphere", L"GTAOFalloffMode", buf, ini.c_str());
}
void overlay(effect_runtime *) {
    bool en = enabled.load();
    if (ImGui::Checkbox("Enable native effects", &en)) { enabled.store(en); save(); }
    for (int k = 0; k < setting_count; ++k) {
        ImGui::PushID(k);
        int step = selected[k].load();
        ImGui::Text("%s: %d%%", k == index(Kind::mb) ? "Camera motion blur" : names[k], percentages[k][step]);
        if (ImGui::SliderInt("##strength", &step, 0, max_step(static_cast<Kind>(k)), "")) {
            selected[k].store(step);
            save();
        }
        if (k == index(Kind::mb)) {
            int obj = object_blur.load();
            ImGui::Text("Per-object motion blur: %d%%", percentages[k][obj]);
            if (ImGui::SliderInt("##object_strength", &obj, 0, steps-1, "")) { object_blur.store(obj); save(); }
            ImGui::TextWrapped("Native total-vector direction is preserved, with camera/object classification weighting. Equal settings reproduce combined blur.");
        }
        if (k == index(Kind::shadow)) {
            int mode = shadow_mode.load();
            if (ImGui::Combo("Contact shadow material experiment", &mode, shadow_mode_names, shadow_modes)) { shadow_mode.store(mode); save(); }
            ImGui::TextWrapped("Alternate changes native parameters. Enable excluded receivers tests the material exclusion for ONE class, preserving facing and bounds. Unknown class mapping. Native is the safe baseline.");
        }
        if (k == index(Kind::gtao)) {
            int n = near_ao.load();
            ImGui::Text("Foreground ambient detail: %d%%", near_ao_values[n]);
            if (ImGui::SliderInt("##near_ao", &n, 0, near_ao_count-1, "")) { near_ao.store(n); save(); }
            ImGui::TextWrapped("Extra native AO contrast on nearby surfaces, fading with depth. Includes clothes and surroundings; not a character mask or bounced light.");
        }
        ImGui::Text("Matches / variants / binds: %u / %u / %u", matches[k].load(), ready_count[k].load(), binds_count[k].load());
        ImGui::PopID();
    }
    ImGui::Separator();
    ImGui::Text("GTAO generator (experimental)");
    int radius = ao_radius.load(), quality = ao_quality.load();
    ImGui::Text("Radius: %d%%", ao_radius_values[radius]);
    if (ImGui::SliderInt("##ao_radius", &radius, 0, radius_count-1, "")) {
        ao_radius.store(radius); save();
    }
    int mat = ao_material.load();
    const char *modes[] = {"Native", "Cross-material 50%", "Cross-material 50% + same-material 125%"};
    if (ImGui::Combo("Material-aware GTAO (EXP)", &mat, modes, 3)) { ao_material.store(mat); save(); }
    ImGui::TextWrapped("Tests all material boundaries, not Edward exclusively. Extra normal texture taps cost GPU time. Captured generator A only.");
    int fall = ao_falloff.load();
    const char *fall_names[] = {"Follow radius (legacy)", "50% native", "75% native", "100% native"};
    if (ImGui::SliderInt("##ao_falloff", &fall, 0, falloff_count-1, "")) { ao_falloff.store(fall); save(); }
    ImGui::SameLine(); ImGui::Text("Distance falloff: %s", fall_names[fall]);
    ImGui::TextWrapped("Independent attenuation distance; search radius remains unchanged. Applies to all surfaces. Fixed falloff modes temporarily bypass material experiments.");
    ImGui::Text("Sampling: %s (%d steps per side, up to %d depth taps)", ao_quality_names[quality],
        ao_step_values[quality], ao_step_values[quality]*8);
    if (ImGui::SliderInt("##ao_quality", &quality, 0, quality_count-1, "")) {
        ao_quality.store(quality); save();
    }
    const int generator_index = index(Kind::gtao_render);
    ImGui::Text("Generator matches / variants / binds: %u / %u / %u",
        matches[generator_index].load(), ready_count[generator_index].load(), binds_count[generator_index].load());
    ImGui::TextWrapped("100% radius + Native sampling = original generator. Higher sampling costs GPU time. Allow temporal AO to settle.");
    if (ImGui::Button("Restore vanilla")) {
        for (auto &v : selected) v.store(native_step);
        object_blur.store(native_step); shadow_mode.store(0); near_ao.store(0);
        ao_radius.store(native_radius); ao_quality.store(native_quality); ao_material.store(0); ao_falloff.store(0);
        enabled.store(false);
        save();
    }
    ImGui::SameLine();
    if (ImGui::Button("Suggested values")) {
        selected[0].store(3); selected[1].store(6); selected[2].store(4); selected[3].store(6); selected[4].store(0);
        object_blur.store(6); shadow_mode.store(0); near_ao.store(0);
        ao_radius.store(native_radius); ao_quality.store(native_quality); ao_material.store(0); ao_falloff.store(0);
        enabled.store(true); save();
    }
    ImGui::TextWrapped("100% = original. Camera/per-object blur scales the combined native vector via native object-motion classification, preserving cancellation and temporal-upscaler vectors. GTAO strength adjusts filtered ambient visibility; generator radius and radial sampling are independent. Contact shadows remain separate. CAS 0% copies the source pixel; it does not alter DLSS. Only exact captured shaders are patched.");
}
}
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    using reshade::addon_event;
    if (reason == DLL_PROCESS_ATTACH) {
        if (!reshade::register_addon(module)) return FALSE;
        wchar_t path[MAX_PATH];
        const DWORD size = GetModuleFileNameW(module, path, MAX_PATH);
        if (size && size < MAX_PATH) {
            folder.assign(path, size);
            folder.resize(folder.find_last_of(L"\\/") + 1);
        }
        ini = folder + L"BlackFlagAtmosphere.ini";
        logfile = _wfopen((folder + L"BlackFlagAtmosphere.log").c_str(), L"w");
        enabled.store(GetPrivateProfileIntW(L"Atmosphere", L"Enabled", 0, ini.c_str()) != 0);
        const int defaults[setting_count] = {75,200,100,100,100};
        for (int k = 0; k < setting_count; ++k) {
            const int value = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", keys[k], defaults[k], ini.c_str()));
            int closest = native_step;
            for (int i = 0; i <= max_step(static_cast<Kind>(k)); ++i) {
                if (std::abs(percentages[k][i]-value) < std::abs(percentages[k][closest]-value)) closest=i;
            }
            selected[k].store(closest);
        }
        const int mb_idx = index(Kind::mb);
        const int old_blur = percentages[mb_idx][selected[mb_idx].load()];
        auto read_blur = [&](const wchar_t *key) {
            const int value = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", key, old_blur, ini.c_str()));
            int closest = native_step;
            for (int i=0; i<steps; ++i)
                if (std::abs(percentages[mb_idx][i]-value) < std::abs(percentages[mb_idx][closest]-value)) closest = i;
            return closest;
        };
        selected[mb_idx].store(read_blur(L"CameraMotionBlurPercent"));
        object_blur.store(read_blur(L"ObjectMotionBlurPercent"));
        const int foreground = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", L"GTAOForegroundDetailPercent", 0, ini.c_str()));
        for (int i=0;i<near_ao_count;++i) if (near_ao_values[i] == foreground) near_ao.store(i);
        const int alt = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", L"ContactShadowAlternateMode", 0, ini.c_str()));
        if (alt >= 0 && alt < shadow_modes) shadow_mode.store(alt);
        const int radius = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", L"GTAORadiusPercent", 100, ini.c_str()));
        const int quality = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", L"GTAORadialSteps", 6, ini.c_str()));
        for (int i=0;i<radius_count;++i) if (ao_radius_values[i] == radius) ao_radius.store(i);
        for (int i=0;i<quality_count;++i) if (ao_step_values[i] == quality) ao_quality.store(i);
        const int mat = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", L"GTAOMaterialMode", 0, ini.c_str()));
        if (mat >= 0 && mat < 3) ao_material.store(mat);
        const int fall = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", L"GTAOFalloffMode", 0, ini.c_str()));
        if (fall >= 0 && fall < falloff_count) ao_falloff.store(fall);
        log("Black Flag Resynced Atmosphere v0.8 EXP");
        reshade::register_event<addon_event::init_pipeline>(on_pipeline);
        reshade::register_event<addon_event::bind_pipeline>(on_bind);
        reshade::register_event<addon_event::destroy_pipeline>(on_destroy);
        reshade::register_overlay("Black Flag Atmosphere", overlay);
    } else if (reason == DLL_PROCESS_DETACH) {
        reshade::unregister_overlay("Black Flag Atmosphere", overlay);
        reshade::unregister_event<addon_event::destroy_pipeline>(on_destroy);
        reshade::unregister_event<addon_event::bind_pipeline>(on_bind);
        reshade::unregister_event<addon_event::init_pipeline>(on_pipeline);
        reshade::unregister_addon(module);
        if (logfile) fclose(logfile);
        // The DXC modules intentionally remain loaded until process exit.
    }
    return TRUE;
}
