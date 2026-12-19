// Standalone, read-only D3D11 rendering survey for Need for Speed Rivals.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <reshade.hpp>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>
#include <tuple>
#include <unordered_map>
#include <vector>

using namespace reshade::api;
using Microsoft::WRL::ComPtr;
extern "C" __declspec(dllexport) const char *NAME = "Rivals Rendering Probe";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Read-only DX11 shader and binding capture. Press F7 in gameplay.";

namespace {
struct Shader { uint32_t hash=0; char stage='?'; std::vector<unsigned char> code; };
std::mutex mtx;
std::atomic<bool> active{false};
std::unordered_map<uint64_t,Shader> shaders;
std::set<std::pair<char,uint32_t>> saved;
std::set<std::pair<uint32_t,uint32_t>> detailed;
std::set<std::tuple<uint32_t,uint32_t,uintptr_t>> geometry_seen;
FILE *logfile=nullptr;
std::wstring output_dir;
size_t cache_bytes=0;
unsigned frame=0,capture_id=0,draw_number=0,details=0,trace_lines=0,lines=0;
unsigned geometry_details=0,post_details=0,geometry_trace=0,post_trace=0;
bool previous_key=false;
constexpr size_t cache_limit=192ull*1024*1024;
constexpr unsigned capture_frames=3, max_details=180, max_trace=850;
void note(const char *fmt,...) {
    if(!logfile || lines>=120000) return;
    ++lines;
    va_list args; va_start(args,fmt); vfprintf(logfile,fmt,args); va_end(args);
    fputc('\n',logfile);
}

uint32_t hash_code(const void *p,size_t n) {
    uint32_t h=2166136261u;
    auto b=static_cast<const unsigned char*>(p);
    for(size_t i=0;i<n;i++) h=(h^b[i])*16777619u;
    return h;
}
bool velocity_format(DXGI_FORMAT f) {
    switch(f) {
    case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
        return true;
    default: return false;
    }
}
bool depth_format(DXGI_FORMAT f) {
    switch(f) {
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM:
        return true;
    default:return false;
    }
}
struct Binding {
    char kind; unsigned slot; uintptr_t id; unsigned w,h,samples;
    DXGI_FORMAT format,view_format; unsigned flags;
    bool screen() const {return w>=320 && h>=180 && w>=h;}
    bool velocity() const {return screen() && samples==1 && (velocity_format(format)||velocity_format(view_format));}
    bool depth() const {return screen() && ((flags&D3D11_BIND_DEPTH_STENCIL)!=0||depth_format(format)||depth_format(view_format));}
};
template<class View> void append(std::vector<Binding>& list,View *view,char kind,unsigned slot) {
    if(!view)return;
    ComPtr<ID3D11Resource> res; view->GetResource(res.GetAddressOf());
    ComPtr<ID3D11Texture2D> tex;
    if(!res||FAILED(res.As(&tex)))return;
    D3D11_TEXTURE2D_DESC d{}; tex->GetDesc(&d);
    using Desc=typename std::conditional<std::is_same<View,ID3D11ShaderResourceView>::value,D3D11_SHADER_RESOURCE_VIEW_DESC,
      typename std::conditional<std::is_same<View,ID3D11RenderTargetView>::value,D3D11_RENDER_TARGET_VIEW_DESC,
      typename std::conditional<std::is_same<View,ID3D11DepthStencilView>::value,D3D11_DEPTH_STENCIL_VIEW_DESC,
      D3D11_UNORDERED_ACCESS_VIEW_DESC>::type>::type>::type;
    Desc vd{}; view->GetDesc(&vd);
    list.push_back({kind,slot,reinterpret_cast<uintptr_t>(res.Get()),d.Width,d.Height,d.SampleDesc.Count,d.Format,vd.Format,d.BindFlags});
}
void init_pipeline(device *dev,pipeline_layout,uint32_t count,const pipeline_subobject *sub,pipeline p) {
    if(dev->get_api()!=device_api::d3d11||!p.handle)return;
    std::lock_guard<std::mutex> guard(mtx);
    for(uint32_t i=0;i<count;i++){
        char stage='?';
        switch(sub[i].type){
        case pipeline_subobject_type::vertex_shader: stage='v';break;
        case pipeline_subobject_type::pixel_shader: stage='p';break;
        case pipeline_subobject_type::compute_shader: stage='c';break;
        default:continue;
        }
        if(!sub[i].count||!sub[i].data)continue;
        auto &d=*static_cast<const shader_desc*>(sub[i].data);
        if(!d.code||!d.code_size)continue;
        auto old=shaders.find(p.handle);
        if(old!=shaders.end()){cache_bytes-=old->second.code.size();shaders.erase(old);}
        Shader s; s.stage=stage;s.hash=hash_code(d.code,d.code_size);
        if(d.code_size<=cache_limit-cache_bytes){
            auto b=static_cast<const unsigned char*>(d.code);
            s.code.assign(b,b+d.code_size);cache_bytes+=s.code.size();
        }
        shaders.emplace(p.handle,std::move(s));
    }
}
void destroy_pipeline(device*,pipeline p){
    std::lock_guard<std::mutex> guard(mtx);
    auto it=shaders.find(p.handle);if(it!=shaders.end()){cache_bytes-=it->second.code.size();shaders.erase(it);}
}
const Shader *find_shader(const void *p,char expected) {
    auto i=shaders.find(reinterpret_cast<uint64_t>(p));
    return i!=shaders.end()&&i->second.stage==expected?&i->second:nullptr;
}
void dump_shader(const Shader *s){
    if(!s||s->code.empty()||saved.size()>=256)return;
    if(!saved.emplace(s->stage,s->hash).second)return;
    wchar_t file[80]; swprintf(file,80,L"\\%lc_%08X.cso",wchar_t(s->stage),s->hash);
    if(FILE *f=_wfopen((output_dir+file).c_str(),L"wb")) {
       fwrite(s->code.data(),1,s->code.size(),f);fclose(f);
    }
    ComPtr<ID3D11ShaderReflection> r;
    if(FAILED(D3DReflect(s->code.data(),s->code.size(),__uuidof(ID3D11ShaderReflection),reinterpret_cast<void**>(r.GetAddressOf())))||!r)return;
    D3D11_SHADER_DESC sd{}; if(FAILED(r->GetDesc(&sd)))return;
    note("REFLECT %c %08X resources=%u cbuffers=%u",s->stage,s->hash,sd.BoundResources,sd.ConstantBuffers);
    for(UINT i=0;i<std::min(sd.BoundResources,48u);i++){
        D3D11_SHADER_INPUT_BIND_DESC bd{};
        if(SUCCEEDED(r->GetResourceBindingDesc(i,&bd)))note("  bind %s type=%u slot=%u count=%u",bd.Name?bd.Name:"?",unsigned(bd.Type),bd.BindPoint,bd.BindCount);
    }
    for(UINT i=0;i<std::min(sd.ConstantBuffers,14u);i++){
        auto *cb=r->GetConstantBufferByIndex(i);D3D11_SHADER_BUFFER_DESC cd{};
        if(!cb||FAILED(cb->GetDesc(&cd)))continue;
        note("  cbuffer %s bytes=%u",cd.Name?cd.Name:"?",cd.Size);
        for(UINT j=0;j<std::min(cd.Variables,32u);j++){
            auto *v=cb->GetVariableByIndex(j);D3D11_SHADER_VARIABLE_DESC vd{};
            if(v&&SUCCEEDED(v->GetDesc(&vd)))note("    %s offset=%u size=%u",vd.Name?vd.Name:"?",vd.StartOffset,vd.Size);
        }
    }
}
void constant_sizes(ID3D11DeviceContext *ctx,char stage){
    ID3D11Buffer *bs[14]{};
    if(stage=='v')ctx->VSGetConstantBuffers(0,14,bs);
    else if(stage=='p')ctx->PSGetConstantBuffers(0,14,bs);
    else ctx->CSGetConstantBuffers(0,14,bs);
    for(unsigned i=0;i<14;i++)if(bs[i]){
        D3D11_BUFFER_DESC d{};bs[i]->GetDesc(&d);
        note("  %c b%u id=%p bytes=%u",stage,i,static_cast<void*>(bs[i]),d.ByteWidth);
        bs[i]->Release();
    }
}
void process(command_list *cmd,bool compute,bool fullscreen_hint,unsigned count) {
    if(!active.load(std::memory_order_relaxed)||!cmd||cmd->get_device()->get_api()!=device_api::d3d11)return;
    auto *ctx=reinterpret_cast<ID3D11DeviceContext*>(cmd->get_native());if(!ctx)return;
    std::lock_guard<std::mutex> guard(mtx);
    if(!active.load(std::memory_order_relaxed))return;
    ++draw_number;
    // Bounded capture; still records the late passes of typical frames.
    if(draw_number>16000)return;
    ComPtr<ID3D11PixelShader> ps;ComPtr<ID3D11VertexShader> vs;ComPtr<ID3D11ComputeShader> cs;
    if(compute)ctx->CSGetShader(cs.GetAddressOf(),nullptr,nullptr);
    else {ctx->PSGetShader(ps.GetAddressOf(),nullptr,nullptr);ctx->VSGetShader(vs.GetAddressOf(),nullptr,nullptr);}
    const Shader *main=compute?find_shader(cs.Get(),'c'):find_shader(ps.Get(),'p');
    const Shader *vert=compute?nullptr:find_shader(vs.Get(),'v');
    const uint32_t mh=main?main->hash:0, vh=vert?vert->hash:0;
    std::vector<Binding> bs;bs.reserve(24);
    ID3D11ShaderResourceView *srv[128]{};
    if(compute)ctx->CSGetShaderResources(0,128,srv);else ctx->PSGetShaderResources(0,128,srv);
    for(unsigned i=0;i<128;i++)if(srv[i]){append(bs,srv[i],'t',i);srv[i]->Release();}
    if(compute){
        ID3D11UnorderedAccessView *u[8]{};ctx->CSGetUnorderedAccessViews(0,8,u);
        for(unsigned i=0;i<8;i++)if(u[i]){append(bs,u[i],'u',i);u[i]->Release();}
    }else{
        ID3D11RenderTargetView *rt[8]{};ID3D11DepthStencilView *d=nullptr;ctx->OMGetRenderTargets(8,rt,&d);
        for(unsigned i=0;i<8;i++)if(rt[i]){append(bs,rt[i],'r',i);rt[i]->Release();}
        if(d){append(bs,d,'d',0);d->Release();}
    }
    bool vr=false,vw=false,depth=false,screen_out=false;unsigned outputs=0;uintptr_t output_id=0;
    for(const Binding &b:bs){
        if(b.kind=='t'){vr|=b.velocity();depth|=b.depth();}
        if(b.kind=='r'||b.kind=='u'){vw|=b.velocity();screen_out|=b.screen();++outputs;if(!output_id)output_id=b.id;}
    }
    // Screen-sized texture formats are only heuristics. Log all plausible fullscreen
    // stages and all MRT slots (velocity can be a secondary target).
    const bool interesting=vw||vr||(screen_out&&(fullscreen_hint||compute))||(screen_out&&outputs>1);
    if(!interesting)return;
    const bool post=fullscreen_hint||compute;
    const bool trace_post=post&&post_trace<200;
    const bool trace_geometry=!post&&(vw||vr)&&geometry_trace<45&&geometry_seen.emplace(mh,vh,output_id).second;
    if(trace_lines<max_trace && (trace_post||trace_geometry)){
        ++trace_lines;if(post)++post_trace;else ++geometry_trace;
        note("PASS c=%u frame=%u draw=%u ctx=%s stage=%c ps/cs=%08X vs=%08X count=%u vr=%d vw=%d depth=%d out=%u",
            capture_id,frame,draw_number,ctx->GetType()==D3D11_DEVICE_CONTEXT_DEFERRED?"deferred":"immediate",
            compute?'c':'p',mh,vh,count,vr,vw,depth,outputs);
        // Trace the actual input/output texture identities to correlate consecutive passes.
        for(const Binding &b:bs)if(b.screen()&&(b.kind!='t'||b.velocity()||b.depth()||fullscreen_hint||compute))
            note("  %c%u id=0x%llX %ux%u fmt=%u view=%u samples=%u",b.kind,b.slot,(unsigned long long)b.id,b.w,b.h,unsigned(b.format),unsigned(b.view_format),b.samples);
    }
    if(details>=max_details || (post?post_details>=135:geometry_details>=45) || !detailed.emplace(mh,vh).second)return;
    ++details;if(post)++post_details;else ++geometry_details;
    note("DETAIL %c %08X vs=%08X native=%p",compute?'c':'p',mh,vh,compute?static_cast<void*>(cs.Get()):static_cast<void*>(ps.Get()));
    for(const Binding &b:bs)note("  %c%u id=0x%llX %ux%u fmt=%u view=%u samples=%u flags=0x%X",b.kind,b.slot,(unsigned long long)b.id,b.w,b.h,unsigned(b.format),unsigned(b.view_format),b.samples,b.flags);
    constant_sizes(ctx,compute?'c':'p');if(!compute)constant_sizes(ctx,'v');
    dump_shader(main);dump_shader(vert);
}
bool draw(command_list *cmd,uint32_t vertices,uint32_t,uint32_t,uint32_t){process(cmd,false,vertices==3||vertices==4||vertices==6,vertices);return false;}
bool draw_indexed(command_list *cmd,uint32_t indices,uint32_t,uint32_t,int32_t,uint32_t){process(cmd,false,indices==6,indices);return false;}
bool indirect(command_list *cmd,indirect_command type,resource,uint64_t,uint32_t count,uint32_t){
    // Do not accidentally classify indirect dispatch as graphics.
    process(cmd,type==indirect_command::dispatch,false,count);return false;
}
bool dispatch(command_list *cmd,uint32_t x,uint32_t y,uint32_t){process(cmd,true,false,x*y);return false;}
void init_device(device *dev){
    if(dev->get_api()==device_api::d3d11){std::lock_guard<std::mutex> g(mtx);note("DX11 device %p",reinterpret_cast<void*>(dev->get_native()));if(logfile)fflush(logfile);}
}
void present(effect_runtime *runtime){
    if(!runtime||runtime->get_device()->get_api()!=device_api::d3d11)return;
    bool key=(GetAsyncKeyState(VK_F7)&0x8000)!=0;
    std::lock_guard<std::mutex> g(mtx);
    if(active.load(std::memory_order_relaxed)){
        note("FRAME_END capture=%u frame=%u draws=%u details=%u trace=%u",capture_id,frame,draw_number,details,trace_lines);
        draw_number=0;geometry_trace=post_trace=0;geometry_seen.clear();++frame;
        if(frame>=capture_frames){
            active.store(false,std::memory_order_relaxed);
            note("CAPTURE_COMPLETE %u saved=%zu cached=%zu cache_bytes=%zu",capture_id,saved.size(),shaders.size(),cache_bytes);
        }
        if(logfile)fflush(logfile);
    }
    if(key&&!previous_key&&!active.load(std::memory_order_relaxed)){
        ++capture_id;frame=draw_number=details=trace_lines=0;geometry_details=post_details=geometry_trace=post_trace=0;detailed.clear();geometry_seen.clear();
        note("CAPTURE_BEGIN %u (3 presented frames) cached_shaders=%zu bytes=%zu",capture_id,shaders.size(),cache_bytes);
        if(logfile)fflush(logfile);active.store(true,std::memory_order_relaxed);
    }
    previous_key=key;
}
void start(HMODULE module){
    wchar_t path[MAX_PATH];DWORD n=GetModuleFileNameW(module,path,MAX_PATH);
    if(!n||n>=MAX_PATH)return;
    std::wstring p(path,n);auto dot=p.find_last_of(L'.');if(dot!=std::wstring::npos)p.resize(dot);
    logfile=_wfopen((p+L".log").c_str(),L"w");
    output_dir=p+L"-shaders";CreateDirectoryW(output_dir.c_str(),nullptr);
    note("Rivals probe v0.1.1 | F7 = capture next three frames | no drawing changes");
    if(logfile)fflush(logfile);
}
}
BOOL APIENTRY DllMain(HMODULE module,DWORD reason,LPVOID){
    if(reason==DLL_PROCESS_ATTACH){
        if(!reshade::register_addon(module))return FALSE;
        start(module);
        reshade::register_event<reshade::addon_event::init_device>(init_device);
        reshade::register_event<reshade::addon_event::init_pipeline>(init_pipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(destroy_pipeline);
        reshade::register_event<reshade::addon_event::draw>(draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(draw_indexed);
        reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(indirect);
        reshade::register_event<reshade::addon_event::dispatch>(dispatch);
        reshade::register_event<reshade::addon_event::reshade_present>(present);
    }else if(reason==DLL_PROCESS_DETACH){
        active.store(false,std::memory_order_relaxed);
        reshade::unregister_addon(module);
        if(logfile){fclose(logfile);logfile=nullptr;}
    }
    return TRUE;
}
