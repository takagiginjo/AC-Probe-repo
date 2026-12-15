// Probe for Assassin's Creed Unity and Syndicate (Direct3D 11), a ReShade
// add-on that only looks and writes what it saw into a log. It changes nothing
// in the game.
//
// What it is after: does the game's TXAA come with a motion vector buffer,
// where is it, is the picture multisampled, and which shaders read what. With
// that, a motion blur like the one for Origins and Odyssey can be planned.
//
// It does three things:
//   1. When the game creates a shader, it reads the identifier-like strings out
//      of the compiled code. A shader that mentions motion, velocity, temporal,
//      TXAA, TAA, reprojection, jitter or history is "flagged": its names are
//      logged and the compiled shader is saved next to the add-on, so it can be
//      read with fxc /dumpbin.
//   2. The first few times a flagged shader draws, it logs what is bound: the
//      render targets, every texture read, the constant buffer sizes.
//   3. For a few hundred frames it counts the render targets and depth buffers
//      the game draws into, with size, format and multisampling.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <reshade.hpp>

#include <d3d11_1.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace reshade::api;

#ifndef ACMB_GAME
#define ACMB_GAME "Unity and Syndicate"
#endif

extern "C" __declspec(dllexport) const char *NAME = "Probe (" ACMB_GAME ")";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Writes what the game does with TXAA and motion vectors into a log. Changes nothing.";

//----------------------------------------------------------------------------
// Log

static FILE *g_log = nullptr;
static std::mutex g_log_mutex;
static int g_log_lines = 0;
static std::wstring g_dump_dir;

static void note(const char *fmt, ...)
{
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (!g_log || g_log_lines >= 5000)
        return;
    ++g_log_lines;
    char text[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    fprintf(g_log, "%s\n", text);
    fflush(g_log);
}

static void open_log(HMODULE module)
{
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return;
    std::wstring p(path, n);
    const size_t dot = p.find_last_of(L'.');
    if (dot != std::wstring::npos)
        p.resize(dot);
    g_log = _wfopen((p + L".log").c_str(), L"w");
    g_dump_dir = p + L"-shaders";
    CreateDirectoryW(g_dump_dir.c_str(), nullptr);
}

//----------------------------------------------------------------------------
// Shaders

static const char *KEYWORDS[] = {"motion", "velocity", "temporal", "txaa", "taa", "reproj", "jitter", "history", "mfaa"
#ifdef LEGION_PROBE
, "dlss", "ngx", "upscale", "reactive", "tonemap", "bloom"
#endif
};

struct shader_info
{
    bool compute = false;
    unsigned hash = 0;
    std::string names;     // the flagged identifier strings
    unsigned detail_logged = 0;
    bool priority = false; // names that say motion blur, velocity or temporal AA: logged first and in full
};

static std::unordered_map<void *, shader_info> g_flagged;
static std::shared_mutex g_flagged_mutex;

// Every pixel and compute shader the game creates, kept so that the ones found
// by what they do, rather than by their names, can be saved later. Engines that
// strip the names (Unreal's shipping builds) leave nothing to scan for.
struct stored_shader
{
    std::vector<unsigned char> code;
    unsigned hash = 0;
    bool compute = false;
};
static std::unordered_map<void *, stored_shader> g_all;
static std::shared_mutex g_all_mutex;
static size_t g_all_bytes = 0;
static std::unordered_map<void *, unsigned> g_checked; // draws examined per shader, by what it binds
static unsigned g_velocity_logged = 0;
static unsigned g_flagged_count = 0, g_dumped = 0, g_dumped_priority = 0, g_detail_total = 0, g_priority_logged = 0;

static bool contains_ci(const std::string &text, const char *needle)
{
    const size_t n = strlen(needle);
    if (text.size() < n)
        return false;
    for (size_t i = 0; i + n <= text.size(); ++i)
    {
        size_t k = 0;
        while (k < n && std::tolower(static_cast<unsigned char>(text[i + k])) == needle[k])
            ++k;
        if (k == n)
            return true;
    }
    return false;
}

static unsigned fnv1a(const void *data, size_t size)
{
    unsigned h = 2166136261u;
    const unsigned char *p = static_cast<const unsigned char *>(data);
    for (size_t i = 0; i < size; ++i)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

// Identifier-like runs of printable characters in the compiled shader: the
// names of resources, constant buffers and variables live there.
static std::vector<std::string> identifier_runs(const void *code, size_t size)
{
    std::vector<std::string> out;
    const unsigned char *p = static_cast<const unsigned char *>(code);
    size_t i = 0;
    auto ident = [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '.' || c == '$'; };
    while (i < size)
    {
        if (!ident(p[i]))
        {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < size && ident(p[j]))
            ++j;
        if (j - i >= 4 && j - i <= 80)
            out.emplace_back(reinterpret_cast<const char *>(p + i), j - i);
        i = j;
    }
    return out;
}

static void dump_shader(const void *code, size_t size, unsigned hash, bool compute, bool priority)
{
    // Engines with many shader permutations (Unreal) create hundreds; the ones
    // that matter get their own allowance.
    if (g_dump_dir.empty() || (priority ? g_dumped_priority >= 120 : g_dumped >= 40))
        return;
    ++(priority ? g_dumped_priority : g_dumped);
    wchar_t name[64];
    swprintf(name, 64, L"\\%s_%08X.cso", compute ? L"cs" : L"ps", hash);
    FILE *f = _wfopen((g_dump_dir + name).c_str(), L"wb");
    if (f)
    {
        fwrite(code, 1, size, f);
        fclose(f);
    }
}

// What the shader's reflection says it binds.
static void log_reflection(const void *code, size_t size, unsigned hash)
{
    ComPtr<ID3D11ShaderReflection> refl;
    if (FAILED(D3DReflect(code, size, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void **>(refl.GetAddressOf()))) ||
        !refl)
    {
        note("  %08X: no reflection data", hash);
        return;
    }
    D3D11_SHADER_DESC sd = {};
    refl->GetDesc(&sd);
    std::string binds;
    for (UINT i = 0; i < sd.BoundResources && i < 24; ++i)
    {
        D3D11_SHADER_INPUT_BIND_DESC bd = {};
        if (FAILED(refl->GetResourceBindingDesc(i, &bd)))
            continue;
        char one[160];
        snprintf(one, sizeof(one), " %s(type %d, slot %u)", bd.Name, int(bd.Type), bd.BindPoint);
        binds += one;
    }
    note("  %08X binds:%s", hash, binds.c_str());
    for (UINT i = 0; i < sd.ConstantBuffers && i < 8; ++i)
    {
        ID3D11ShaderReflectionConstantBuffer *cb = refl->GetConstantBufferByIndex(i);
        D3D11_SHADER_BUFFER_DESC bd = {};
        if (!cb || FAILED(cb->GetDesc(&bd)))
            continue;
        std::string vars;
        for (UINT v = 0; v < bd.Variables && v < 40; ++v)
        {
            ID3D11ShaderReflectionVariable *var = cb->GetVariableByIndex(v);
            D3D11_SHADER_VARIABLE_DESC vd = {};
            if (!var || FAILED(var->GetDesc(&vd)))
                continue;
            char one[160];
            snprintf(one, sizeof(one), " %s@%u", vd.Name, vd.StartOffset);
            vars += one;
            // One level of struct members, where a big struct holds everything.
            ID3D11ShaderReflectionType *t = var->GetType();
            D3D11_SHADER_TYPE_DESC td = {};
            if (t && SUCCEEDED(t->GetDesc(&td)) && td.Members > 0)
            {
                for (UINT m = 0; m < td.Members && m < 60; ++m)
                {
                    const char *mn = t->GetMemberTypeName(m);
                    ID3D11ShaderReflectionType *mt = t->GetMemberTypeByIndex(m);
                    D3D11_SHADER_TYPE_DESC md = {};
                    if (mn && mt && SUCCEEDED(mt->GetDesc(&md)))
                    {
                        snprintf(one, sizeof(one), " %s.%s@%u", vd.Name, mn, vd.StartOffset + md.Offset);
                        vars += one;
                    }
                }
            }
        }
        note("  %08X cbuffer %s, %u bytes:%s", hash, bd.Name, bd.Size, vars.c_str());
    }
}

static void on_init_pipeline(device *dev, pipeline_layout, uint32_t count, const pipeline_subobject *subobjects,
                             pipeline pipe)
{
    if (dev->get_api() != device_api::d3d11 || pipe.handle == 0)
        return;
    for (uint32_t i = 0; i < count; ++i)
    {
        const bool ps = subobjects[i].type == pipeline_subobject_type::pixel_shader;
        const bool cs = subobjects[i].type == pipeline_subobject_type::compute_shader;
        if ((!ps && !cs) || subobjects[i].count == 0)
            continue;
        const shader_desc *desc = static_cast<const shader_desc *>(subobjects[i].data);
        if (!desc || !desc->code || desc->code_size == 0)
            continue;

        const unsigned all_hash = fnv1a(desc->code, desc->code_size);
        {
            std::unique_lock<std::shared_mutex> lock(g_all_mutex);
            if (g_all_bytes + desc->code_size <= (size_t(300) << 20))
            {
                stored_shader st;
                st.code.assign(static_cast<const unsigned char *>(desc->code),
                               static_cast<const unsigned char *>(desc->code) + desc->code_size);
                st.hash = all_hash;
                st.compute = cs;
                g_all_bytes += desc->code_size;
                g_all[reinterpret_cast<void *>(pipe.handle)] = std::move(st);
            }
        }

        std::string names;
        unsigned found = 0;
        for (const std::string &run : identifier_runs(desc->code, desc->code_size))
        {
            for (const char *k : KEYWORDS)
            {
                if (contains_ci(run, k))
                {
                    if (names.find(" " + run + " ") == std::string::npos && found < 10)
                    {
                        names += " " + run + " ";
                        ++found;
                    }
                    break;
                }
            }
        }
        if (found == 0)
            continue;

        shader_info info;
        info.compute = cs;
        info.hash = all_hash;
        info.names = names;
        info.priority = contains_ci(names, "motionblur") || contains_ci(names, "velocity") ||
                        contains_ci(names, "temporalaa") || contains_ci(names, "motion_blur");
        {
            std::unique_lock<std::shared_mutex> lock(g_flagged_mutex);
            g_flagged[reinterpret_cast<void *>(pipe.handle)] = info;
            ++g_flagged_count;
        }
        if (g_flagged_count <= 30 || (info.priority && g_priority_logged++ < 60))
        {
            note("flagged %s shader %p hash %08X, %zu bytes, names:%s", cs ? "compute" : "pixel",
                 reinterpret_cast<void *>(pipe.handle), info.hash, desc->code_size, names.c_str());
            log_reflection(desc->code, desc->code_size, info.hash);
        }
        dump_shader(desc->code, desc->code_size, info.hash, cs, info.priority);
    }
}

static void on_destroy_pipeline(device *, pipeline pipe)
{
    {
        std::unique_lock<std::shared_mutex> lock(g_flagged_mutex);
        g_flagged.erase(reinterpret_cast<void *>(pipe.handle));
    }
    std::unique_lock<std::shared_mutex> lock(g_all_mutex);
    auto it = g_all.find(reinterpret_cast<void *>(pipe.handle));
    if (it != g_all.end())
    {
        g_all_bytes -= it->second.code.size();
        g_all.erase(it);
    }
}

//----------------------------------------------------------------------------
// What is bound at a draw

static std::string describe_resource(ID3D11Resource *r)
{
    if (!r)
        return "null";
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    char buf[200];
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
    {
        ComPtr<ID3D11Texture2D> t;
        if (SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(t.GetAddressOf()))))
        {
            D3D11_TEXTURE2D_DESC d = {};
            t->GetDesc(&d);
            snprintf(buf, sizeof(buf), "tex2d %ux%u format %u samples %u mips %u array %u", d.Width, d.Height,
                     unsigned(d.Format), d.SampleDesc.Count, d.MipLevels, d.ArraySize);
            return buf;
        }
    }
    else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER)
    {
        ComPtr<ID3D11Buffer> b;
        if (SUCCEEDED(r->QueryInterface(IID_PPV_ARGS(b.GetAddressOf()))))
        {
            D3D11_BUFFER_DESC d = {};
            b->GetDesc(&d);
            snprintf(buf, sizeof(buf), "buffer %u bytes", d.ByteWidth);
            return buf;
        }
    }
    snprintf(buf, sizeof(buf), "resource type %d", int(dim));
    return buf;
}

static void log_detail(ID3D11DeviceContext *ctx, const shader_info &info, void *shader)
{
    note("draw with flagged %s shader %p hash %08X:", info.compute ? "compute" : "pixel", shader, info.hash);

    ID3D11RenderTargetView *rtvs[8] = {};
    ID3D11DepthStencilView *dsv = nullptr;
    ctx->OMGetRenderTargets(8, rtvs, &dsv);
    for (int i = 0; i < 8; ++i)
    {
        if (!rtvs[i])
            continue;
        ComPtr<ID3D11Resource> r;
        rtvs[i]->GetResource(r.GetAddressOf());
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rtvs[i]->GetDesc(&rd);
        note("  render target %d: %s (view format %u)", i, describe_resource(r.Get()).c_str(), unsigned(rd.Format));
        rtvs[i]->Release();
    }
    if (dsv)
    {
        ComPtr<ID3D11Resource> r;
        dsv->GetResource(r.GetAddressOf());
        note("  depth target: %s", describe_resource(r.Get()).c_str());
        dsv->Release();
    }

    ID3D11ShaderResourceView *srvs[128] = {};
    if (info.compute)
        ctx->CSGetShaderResources(0, 128, srvs);
    else
        ctx->PSGetShaderResources(0, 128, srvs);
    for (UINT i = 0; i < 128; ++i)
    {
        if (!srvs[i])
            continue;
        ComPtr<ID3D11Resource> r;
        srvs[i]->GetResource(r.GetAddressOf());
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srvs[i]->GetDesc(&sd);
        note("  reads t%u: %s (view format %u)", i, describe_resource(r.Get()).c_str(), unsigned(sd.Format));
        srvs[i]->Release();
    }

    if (info.compute)
    {
        ID3D11UnorderedAccessView *uavs[8] = {};
        ctx->CSGetUnorderedAccessViews(0, 8, uavs);
        for (UINT i = 0; i < 8; ++i)
        {
            if (!uavs[i])
                continue;
            ComPtr<ID3D11Resource> r;
            uavs[i]->GetResource(r.GetAddressOf());
            note("  writes u%u: %s", i, describe_resource(r.Get()).c_str());
            uavs[i]->Release();
        }
    }

    ComPtr<ID3D11DeviceContext1> ctx1;
    if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(ctx1.GetAddressOf()))))
    {
        std::string cbs;
        for (UINT slot = 0; slot < 14; ++slot)
        {
            ComPtr<ID3D11Buffer> b;
            UINT first = 0, num = 0;
            if (info.compute)
                ctx1->CSGetConstantBuffers1(slot, 1, b.GetAddressOf(), &first, &num);
            else
                ctx1->PSGetConstantBuffers1(slot, 1, b.GetAddressOf(), &first, &num);
            if (!b)
                continue;
            D3D11_BUFFER_DESC bd = {};
            b->GetDesc(&bd);
            char one[96];
            snprintf(one, sizeof(one), " b%u=%u", slot, bd.ByteWidth);
            cbs += one;
        }
        note("  constant buffers (bytes):%s", cbs.c_str());
    }
}

//----------------------------------------------------------------------------
// Survey of what the game draws into

static std::mutex g_state_mutex;
static unsigned g_frame = 0;
static std::map<std::array<unsigned, 4>, unsigned> g_targets; // width, height, format, samples -> draws
static std::map<std::array<unsigned, 4>, unsigned> g_depths;
static unsigned g_draws_immediate = 0, g_draws_deferred = 0;

static void survey(ID3D11DeviceContext *ctx)
{
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), dsv.GetAddressOf());
    if (rtv)
    {
        ComPtr<ID3D11Resource> r;
        rtv->GetResource(r.GetAddressOf());
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)))
        {
            D3D11_TEXTURE2D_DESC d = {};
            t->GetDesc(&d);
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rtv->GetDesc(&rd);
            ++g_targets[{d.Width, d.Height, unsigned(rd.Format ? rd.Format : d.Format), d.SampleDesc.Count}];
        }
    }
    if (dsv)
    {
        ComPtr<ID3D11Resource> r;
        dsv->GetResource(r.GetAddressOf());
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)))
        {
            D3D11_TEXTURE2D_DESC d = {};
            t->GetDesc(&d);
            ++g_depths[{d.Width, d.Height, unsigned(d.Format), d.SampleDesc.Count}];
        }
    }
}

static void log_survey()
{
    auto dump = [](const char *title, const std::map<std::array<unsigned, 4>, unsigned> &m) {
        std::vector<std::pair<unsigned, std::array<unsigned, 4>>> v;
        for (const auto &e : m)
            if (e.first[0] >= 480)
                v.push_back({e.second, e.first});
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        note("%s (width at least 480, most drawn into first):", title);
        for (size_t i = 0; i < v.size() && i < 40; ++i)
            note("  %ux%u format %u samples %u: %u draws", v[i].second[0], v[i].second[1], v[i].second[2],
                 v[i].second[3], v[i].first);
    };
    dump("render targets", g_targets);
    dump("depth buffers", g_depths);
    note("draws seen: %u on the immediate context, %u on deferred contexts", g_draws_immediate, g_draws_deferred);
}

//----------------------------------------------------------------------------
// Events

static bool is_velocity_format(DXGI_FORMAT f)
{
    
#ifdef LEGION_PROBE
    if (f == DXGI_FORMAT_R32G32_FLOAT || f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R16G16B16A16_UNORM) return true;
#endif
    return f == DXGI_FORMAT_R16G16_UNORM || f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R16G16_SNORM ||
           f == DXGI_FORMAT_R16G16_TYPELESS;
}

// For shaders that were not flagged by name: the first few draws of each are
// looked at, and one that reads or writes a screen-sized two-channel 16-bit
// texture (what a velocity buffer is) is logged in full and saved.
static void check_by_binding(ID3D11DeviceContext *ctx, void *shader, bool compute)
{
    #ifdef LEGION_PROBE
    if (g_frame < 30 || g_frame >= 7200 || g_velocity_logged >= 60)
#else
    if (g_frame < 30 || g_frame >= 600 || g_velocity_logged >= 60)
#endif
        return;
    unsigned &n = g_checked[shader];
    if (n >= 3)
        return;
    ++n;

    bool reader = false, writer = false;
    ID3D11ShaderResourceView *srvs[128] = {};
    if (compute)
        ctx->CSGetShaderResources(0, 128, srvs);
    else
        ctx->PSGetShaderResources(0, 128, srvs);
    for (UINT i = 0; i < 128; ++i)
    {
        if (!srvs[i])
            continue;
        ComPtr<ID3D11Resource> r;
        srvs[i]->GetResource(r.GetAddressOf());
        ComPtr<ID3D11Texture2D> t;
        if (r && SUCCEEDED(r.As(&t)))
        {
            D3D11_TEXTURE2D_DESC d = {};
            t->GetDesc(&d);
            if (d.Width >= 960 && d.SampleDesc.Count == 1 && is_velocity_format(d.Format))
                reader = true;
        }
        srvs[i]->Release();
    }
    if (!compute)
    {
        ComPtr<ID3D11RenderTargetView> rtv;
        ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        if (rtv)
        {
            ComPtr<ID3D11Resource> r;
            rtv->GetResource(r.GetAddressOf());
            ComPtr<ID3D11Texture2D> t;
            if (r && SUCCEEDED(r.As(&t)))
            {
                D3D11_TEXTURE2D_DESC d = {};
                t->GetDesc(&d);
                if (d.Width >= 960 && d.SampleDesc.Count == 1 && is_velocity_format(d.Format))
                    writer = true;
            }
        }
    }
    if (!reader && !writer)
        return;

    ++g_velocity_logged;
    shader_info info;
    info.compute = compute;
    info.names = reader ? " (reads a velocity-like texture) " : " (writes a velocity-like target) ";
    std::vector<unsigned char> code;
    {
        std::shared_lock<std::shared_mutex> lock(g_all_mutex);
        auto it = g_all.find(shader);
        if (it != g_all.end())
        {
            info.hash = it->second.hash;
            code = it->second.code;
        }
    }
    note("velocity-like %s %p hash %08X, %zu bytes:%s", compute ? "compute shader" : "pixel shader", shader, info.hash,
         code.size(), info.names.c_str());
    log_detail(ctx, info, shader);
    if (!code.empty())
        dump_shader(code.data(), code.size(), info.hash, compute, true);
}

static void process(command_list *cmd, bool compute_call)
{
    if (cmd->get_device()->get_api() != device_api::d3d11)
        return;
    ID3D11DeviceContext *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd->get_native());
    if (!ctx)
        return;

    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
        ++g_draws_immediate;
    else
        ++g_draws_deferred;

    if (!compute_call && g_frame >= 60 && g_frame < 360)
        survey(ctx);

    void *shader = nullptr;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11ComputeShader> cs;
    if (compute_call)
    {
        ctx->CSGetShader(cs.GetAddressOf(), nullptr, nullptr);
        shader = cs.Get();
    }
    else
    {
        ctx->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
        shader = ps.Get();
    }
    if (!shader)
        return;

    shader_info info;
    bool flagged = false;
    {
        std::shared_lock<std::shared_mutex> flock(g_flagged_mutex);
        auto it = g_flagged.find(shader);
        if (it != g_flagged.end())
        {
            info = it->second;
            flagged = true;
        }
    }
    if (!flagged)
    {
        check_by_binding(ctx, shader, compute_call);
        return;
    }
    if (g_detail_total >= 90)
        return;
    // A few draws of each flagged shader, once the game is running. The first
    // 40 logs are for anything flagged; the rest only for motion blur, velocity
    // and temporal AA shaders.
    if (g_frame < 30 || (!info.priority && g_detail_total >= 40))
        return;
    {
        std::unique_lock<std::shared_mutex> flock(g_flagged_mutex);
        auto it = g_flagged.find(shader);
        if (it == g_flagged.end() || it->second.detail_logged >= 2)
            return;
        ++it->second.detail_logged;
    }
    ++g_detail_total;
    log_detail(ctx, info, shader);
}

static bool on_draw(command_list *cmd, uint32_t, uint32_t, uint32_t, uint32_t)
{
    process(cmd, false);
    return false;
}

static bool on_draw_indexed(command_list *cmd, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
{
    process(cmd, false);
    return false;
}

static bool on_draw_indirect(command_list *cmd, indirect_command, resource, uint64_t, uint32_t, uint32_t)
{
    process(cmd, false);
    return false;
}

static bool on_dispatch(command_list *cmd, uint32_t, uint32_t, uint32_t)
{
    process(cmd, true);
    return false;
}

static void on_init_device(device *dev)
{
    if (dev->get_api() == device_api::d3d11)
        note("Direct3D 11 device %p created", reinterpret_cast<void *>(dev->get_native()));
}

static void on_present(effect_runtime *)
{
    std::lock_guard<std::mutex> lock(g_state_mutex);
    ++g_frame;
    if (g_frame == 30)
        note("frame 30: %u flagged shaders so far, %u saved (%u of them motion blur, velocity or temporal AA); %zu shaders kept, %zu MB",
             g_flagged_count, g_dumped + g_dumped_priority, g_dumped_priority, g_all.size(), g_all_bytes >> 20);
    if (g_frame == 360)
        log_survey();
    if (g_frame == 1800)
        note("frame 1800: %u flagged shaders, %u saved, %u detail logs, %u velocity-like", g_flagged_count, g_dumped + g_dumped_priority, g_detail_total, g_velocity_logged);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        if (!reshade::register_addon(module))
            return FALSE;
        open_log(module);
        note("Probe (%s) loaded", ACMB_GAME);
        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
        reshade::register_event<reshade::addon_event::draw>(on_draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
        reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
        reshade::register_event<reshade::addon_event::reshade_present>(on_present);
        break;
    case DLL_PROCESS_DETACH:
        reshade::unregister_addon(module);
        if (g_log)
            fclose(g_log);
        break;
    }
    return TRUE;
}
