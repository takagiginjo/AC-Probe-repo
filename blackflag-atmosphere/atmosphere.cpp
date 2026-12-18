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

using namespace reshade::api;
using Microsoft::WRL::ComPtr;
extern "C" __declspec(dllexport) const char *NAME = "Black Flag Resynced Atmosphere";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "Native, opt-in fog and color LUT experiments for Black Flag Resynced 1.0.9.";

namespace {
constexpr uint64_t fog_hash = 0x4bf37c2ae27a46d7ull, lut_hash = 0xf41694234b7b56c5ull;
constexpr int steps = 9, native_step = 4;
enum class Kind { fog, lut };
struct Variants {
    Kind kind;
    std::array<pipeline, steps> p{};
};
std::mutex state_mutex, log_mutex, dxc_mutex;
std::unordered_map<uint64_t, Variants> variants;
std::atomic<int> fog_step{3}, lut_step{3};
std::atomic<bool> enabled{false};
std::atomic<unsigned> fog_matches{0}, lut_matches{0}, fog_ready{0}, lut_ready{0};
std::atomic<unsigned> fog_binds{0}, lut_binds{0};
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
bool patch(Kind kind, int step, std::string &ir) {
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
    if (ir.find("@CS_LUT(") == std::string::npos) return false;
    // Native scene-linear RGB, immediately before its log encoding and the
    // final 3D LUT lookup. Positive temperature is warmer; negative is cooler.
    // Keep green and the rest of the native grade unchanged.
    const float t = static_cast<float>(step - native_step) / native_step;
    const std::string r = "%418 = call float @dx.op.unary.f32(i32 23, float %415)";
    const std::string b = "%424 = call float @dx.op.unary.f32(i32 23, float %417)";
    return once(ir, r, "%acbf_temp_r = fmul fast float %415, " + hex_float(1.0f + 0.12f * t) +
        "\n  %418 = call float @dx.op.unary.f32(i32 23, float %acbf_temp_r)") &&
        once(ir, b, "%acbf_temp_b = fmul fast float %417, " + hex_float(1.0f - 0.18f * t) +
        "\n  %424 = call float @dx.op.unary.f32(i32 23, float %acbf_temp_b)");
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
        if (subs[i].type != pipeline_subobject_type::compute_shader || !subs[i].data || subs[i].count != 1) continue;
        auto &shader = *static_cast<const shader_desc *>(subs[i].data);
        if (!shader.code || !shader.code_size) continue;
        // Byte size prefilter avoids hashing unrelated compute pipelines.
        if (shader.code_size != 5024 && shader.code_size != 7292) continue;
        const uint64_t h = hash(shader.code, shader.code_size);
        if (h != fog_hash && h != lut_hash) continue;
        Kind kind = h == fog_hash ? Kind::fog : Kind::lut;
        auto &matched = kind == Kind::fog ? fog_matches : lut_matches;
        auto &ready = kind == Kind::fog ? fog_ready : lut_ready;
        ++matched;
        log(kind == Kind::fog ? "MATCH CS_IntegrateScattering" : "MATCH CS_LUT");
        Variants v{kind};
        v.p[native_step] = original;
        std::string ir;
        InternalScope guard;
        {
            std::lock_guard<std::mutex> lock(dxc_mutex);
            if (!disassemble(shader, ir)) return;
        }
        for (int step = 0; step < steps; ++step) {
            if (step == native_step) continue;
            std::string edited = ir;
            if (!patch(kind, step, edited)) {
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
            // Compute pipelines have only the supplied shader and original layout;
            // retain all original subobjects (including flags) from ReShade.
            std::vector<pipeline_subobject> clone(subs, subs+n);
            clone[i].data = &replacement;
            pipeline created{};
            if (d->create_pipeline(layout, n, clone.data(), &created) && created.handle) {
                v.p[step] = created;
                ++ready;
                char msg[64]; snprintf(msg, sizeof(msg), "%s step=%d", kind == Kind::fog ? "fog" : "temperature", step);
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
    if (internal || !enabled.load(std::memory_order_relaxed) ||
        !(static_cast<unsigned>(stages) & static_cast<unsigned>(pipeline_stage::compute_shader))) return;
    pipeline replacement{};
    Kind kind = Kind::fog;
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        const auto it = variants.find(original.handle);
        if (it == variants.end()) return;
        kind = it->second.kind;
        const int step = kind == Kind::fog ? fog_step.load() : lut_step.load();
        if (step < 0 || step >= steps || step == native_step) return;
        replacement = it->second.p[step];
    }
    if (!replacement.handle || replacement.handle == original.handle) return;
    InternalScope guard;
    c->bind_pipeline(pipeline_stage::compute_shader, replacement);
    auto &binds = kind == Kind::fog ? fog_binds : lut_binds;
    if (binds.fetch_add(1, std::memory_order_relaxed) == 0) log(kind == Kind::fog ? "ACTIVE fog" : "ACTIVE temperature");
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
    for (int s = 0; s < steps; ++s) if (s != native_step && v.p[s].handle) d->destroy_pipeline(v.p[s]);
}
void save() {
    wchar_t buf[32];
    swprintf_s(buf, L"%d", enabled.load() ? 1 : 0);
    WritePrivateProfileStringW(L"Atmosphere", L"Enabled", buf, ini.c_str());
    swprintf_s(buf, L"%d", fog_step.load()*25);
    WritePrivateProfileStringW(L"Atmosphere", L"FogPercent", buf, ini.c_str());
    swprintf_s(buf, L"%d", (lut_step.load()-4)*25);
    WritePrivateProfileStringW(L"Atmosphere", L"Temperature", buf, ini.c_str());
}
void overlay(effect_runtime *) {
    bool en = enabled.load();
    if (ImGui::Checkbox("Enable native atmosphere experiment", &en)) enabled.store(en);
    int fog = fog_step.load();
    int temp = lut_step.load()-4;
    ImGui::Text("Volumetric scattering: %d%%", fog*25);
    if (ImGui::SliderInt("##fog", &fog, 0, 8, "")) fog_step.store(fog);
    ImGui::Text("Color temperature: %+d (negative = cooler)", temp*25);
    if (ImGui::SliderInt("##temp", &temp, -4, 4, "")) lut_step.store(temp+4);
    if (ImGui::Button("Restore vanilla")) { fog_step.store(4); lut_step.store(4); enabled.store(false); }
    ImGui::SameLine();
    if (ImGui::Button("Suggested values")) { fog_step.store(3); lut_step.store(3); }
    if (ImGui::Button("Save settings")) save();
    ImGui::Separator();
    ImGui::Text("Fog matches / variants / binds: %u / %u / %u", fog_matches.load(), fog_ready.load(), fog_binds.load());
    ImGui::Text("LUT matches / variants / binds: %u / %u / %u", lut_matches.load(), lut_ready.load(), lut_binds.load());
    ImGui::TextWrapped("LUT changes appear when the game regenerates its native color LUT. Fog and temperature are experimental; unmatched or invalid shader variants stay vanilla.");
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
        const int f = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", L"FogPercent", 75, ini.c_str()));
        const int t = static_cast<int>(GetPrivateProfileIntW(L"Atmosphere", L"Temperature", -25, ini.c_str()));
        fog_step.store(std::clamp(f / 25, 0, 8));
        lut_step.store(std::clamp(t / 25 + 4, 0, 8));
        log("Black Flag Resynced Atmosphere v0.1 EXP");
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
