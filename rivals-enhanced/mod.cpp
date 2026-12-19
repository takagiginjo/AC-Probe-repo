#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <imgui.h>
#include <reshade.hpp>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include "blur_shader.hpp"

using namespace reshade::api;
using Microsoft::WRL::ComPtr;
using Event=reshade::addon_event;
namespace {
constexpr char section[]="NFSRivalsEnhanced";
enum Kind {none,generator,consumer};
enum Mode {original,off,vector_blur,velocity_view,mask_view};
struct Controls {
    float strength,maxPixels,sampleCount,mode,nativeMask,autoFlow,depthReject,haveDepth;
};
static_assert(sizeof(Controls)==32);
struct Resources {
    ComPtr<ID3D11PixelShader> shader;
    ComPtr<ID3D11Buffer> cb;
    bool attempted=false;
};
struct Capture {
    ComPtr<ID3D11ShaderResourceView> depth;
    ComPtr<ID3D11Resource> velocity;
};
std::recursive_mutex mutex;
std::unordered_map<uint64_t,Kind> known;
std::unordered_map<command_list*,Kind> bound;
std::unordered_map<command_list*,Capture> captured;
std::unordered_map<device*,Resources> resources;
int mode=vector_blur,intensity=100,max_pixels=96,quality=0,depth_rejection=0;
bool native_mask=true,auto_flow=true;
unsigned generated=0,matched=0,applied=0,fallback=0;
thread_local bool inside=false;
struct Inside { Inside(){inside=true;} ~Inside(){inside=false;} };
void log(const char *s){reshade::log::message(reshade::log::level::info,s);}
uint32_t hash(const void *data,size_t n){
    auto p=static_cast<const uint8_t*>(data);uint32_t h=2166136261u;
    for(size_t i=0;i<n;++i)h=(h^p[i])*16777619u;return h;
}
template<class View> ComPtr<ID3D11Resource> resource(View *v){
    ComPtr<ID3D11Resource> r;if(v)v->GetResource(r.GetAddressOf());return r;
}
bool desc(ID3D11Resource *r,D3D11_TEXTURE2D_DESC &d){
    ComPtr<ID3D11Texture2D> t;if(!r||FAILED(r->QueryInterface(IID_PPV_ARGS(t.GetAddressOf()))))return false;
    t->GetDesc(&d);return d.SampleDesc.Count==1&&d.ArraySize==1;
}
bool dims(const D3D11_TEXTURE2D_DESC &a,const D3D11_TEXTURE2D_DESC &b){
    return a.Width==b.Width&&a.Height==b.Height;
}
void init_pipeline(device *dev,pipeline_layout,uint32_t count,const pipeline_subobject *objects,pipeline p){
    if(inside||dev->get_api()!=device_api::d3d11||!p.handle)return;
    for(uint32_t i=0;i<count;++i){
      if(objects[i].type!=pipeline_subobject_type::pixel_shader||!objects[i].count||!objects[i].data)continue;
      auto &s=*static_cast<const shader_desc*>(objects[i].data);
      if(!s.code||(s.code_size!=2036&&s.code_size!=4844))continue;
      auto h=hash(s.code,s.code_size);
      Kind k=(s.code_size==2036&&h==0x974E2C81)?generator:(s.code_size==4844&&h==0x9AFA3EC0)?consumer:none;
      if(k!=none){std::lock_guard<std::recursive_mutex> lock(mutex);known[p.handle]=k;log(k==generator?"[Rivals] Native velocity generator matched.":"[Rivals] Native motion blur matched.");}
    }
}
void destroy_pipeline(device*,pipeline p){std::lock_guard<std::recursive_mutex> lock(mutex);known.erase(p.handle);}
void bind_pipeline(command_list *cmd,pipeline_stage stages,pipeline p){
    if(inside||cmd->get_device()->get_api()!=device_api::d3d11||!(uint32_t(stages)&uint32_t(pipeline_stage::pixel_shader)))return;
    std::lock_guard<std::recursive_mutex> lock(mutex);
    auto it=known.find(p.handle);if(it!=known.end())bound[cmd]=it->second;else bound.erase(cmd);
}
void destroy_cmd(command_list *cmd){std::lock_guard<std::recursive_mutex> lock(mutex);captured.erase(cmd);bound.erase(cmd);}
void destroy_device(device *dev){std::lock_guard<std::recursive_mutex> lock(mutex);resources.erase(dev);captured.clear();}
void present(effect_runtime *rt){
    if(rt->get_device()->get_api()!=device_api::d3d11)return;
    std::lock_guard<std::recursive_mutex> lock(mutex);captured.clear();
}
Resources &prepare(device *dev,ID3D11DeviceContext *ctx){
    auto &r=resources[dev];
    if(r.attempted)return r;
    r.attempted=true;
    ComPtr<ID3D11Device> native;ctx->GetDevice(native.GetAddressOf());if(!native)return r;
    ComPtr<ID3DBlob> bytecode,error;
    if(FAILED(D3DCompile(kShader,strlen(kShader),"RivalsVMB",nullptr,nullptr,"mainPS","ps_5_0",
                      D3DCOMPILE_OPTIMIZATION_LEVEL3,0,bytecode.GetAddressOf(),error.GetAddressOf()))){
        log("[Rivals] Shader compile failed; stock pass retained.");
        if(error)log(static_cast<const char*>(error->GetBufferPointer()));
        return r;
    }
    Inside internal;
    if(FAILED(native->CreatePixelShader(bytecode->GetBufferPointer(),bytecode->GetBufferSize(),nullptr,r.shader.GetAddressOf())))return r;
    D3D11_BUFFER_DESC d{};d.ByteWidth=sizeof(Controls);d.Usage=D3D11_USAGE_DEFAULT;d.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    if(FAILED(native->CreateBuffer(&d,nullptr,r.cb.GetAddressOf())))r.shader.Reset();
    return r;
}
template<class F> bool draw_impl(command_list *cmd,uint32_t count,uint32_t instances,F issue){
    if(inside||count!=6||instances!=1||cmd->get_device()->get_api()!=device_api::d3d11)return false;
    std::lock_guard<std::recursive_mutex> lock(mutex);
    auto b=bound.find(cmd);if(b==bound.end())return false;
    auto *ctx=reinterpret_cast<ID3D11DeviceContext*>(cmd->get_native());
    if(!ctx||ctx->GetType()!=D3D11_DEVICE_CONTEXT_IMMEDIATE)return false;
    ComPtr<ID3D11PixelShader> stock;ctx->PSGetShader(stock.GetAddressOf(),nullptr,nullptr);
    auto k=known.find(reinterpret_cast<uint64_t>(stock.Get()));
    if(k==known.end()||k->second!=b->second)return false;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ctx->OMGetRenderTargets(1,rtv.GetAddressOf(),dsv.GetAddressOf());
    auto target=resource(rtv.Get());
    D3D11_TEXTURE2D_DESC td{};if(!desc(target.Get(),td))return false;
    if(k->second==generator){
        captured.erase(cmd);
        if(td.Format!=DXGI_FORMAT_R8G8_UNORM||td.Width<320||td.Height<180)return false;
        ComPtr<ID3D11ShaderResourceView> depth;
        ctx->PSGetShaderResources(0,1,depth.GetAddressOf());
        auto dr=resource(depth.Get());D3D11_TEXTURE2D_DESC dd{};
        D3D11_SHADER_RESOURCE_VIEW_DESC vd{};if(depth)depth->GetDesc(&vd);
        if(desc(dr.Get(),dd)&&dims(td,dd)&&vd.Format==DXGI_FORMAT_R24_UNORM_X8_TYPELESS){
            Capture cap;cap.depth=depth;cap.velocity=target;captured[cmd]=std::move(cap);
            ++generated;
        }
        return false;
    }
    ++matched;
    if(mode==original){captured.erase(cmd);return false;}
    auto ci=captured.find(cmd);
    if(ci==captured.end()){++fallback;return false;}
    Capture cap=std::move(ci->second);captured.erase(ci);
    ComPtr<ID3D11ShaderResourceView> color,velocity;
    ctx->PSGetShaderResources(1,1,color.GetAddressOf());
    ctx->PSGetShaderResources(3,1,velocity.GetAddressOf());
    auto cr=resource(color.Get()), vr=resource(velocity.Get()), dr=resource(cap.depth.Get()), dsres=resource(dsv.Get());
    D3D11_TEXTURE2D_DESC cd{},vd{},dd{};
    if(!cr||cr.Get()==target.Get()||vr.Get()!=cap.velocity.Get()||!desc(cr.Get(),cd)||!desc(vr.Get(),vd)
       ||!dims(cd,td)||!dims(vd,td)||td.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT||
       cd.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT||vd.Format!=DXGI_FORMAT_R8G8_UNORM){++fallback;return false;}
    const bool valid_depth=dr&&dr.Get()!=dsres.Get()&&dr.Get()!=target.Get()&&desc(dr.Get(),dd)&&dims(td,dd);
    auto &r=prepare(cmd->get_device(),ctx);
    if(!r.shader||!r.cb){++fallback;return false;}
    Controls controls{float(intensity)*0.01f,float(max_pixels),quality?16.f:8.f,float(mode),
                      native_mask?1.f:0.f,auto_flow?1.f:0.f,float(depth_rejection)*0.01f,valid_depth?1.f:0.f};
    ComPtr<ID3D11Buffer> oldCB;
    ComPtr<ID3D11ShaderResourceView> oldDepth;
    ctx->PSGetConstantBuffers(13,1,oldCB.GetAddressOf());ctx->PSGetShaderResources(0,1,oldDepth.GetAddressOf());
    {
        Inside internal;
        ctx->UpdateSubresource(r.cb.Get(),0,nullptr,&controls,0,0);
        ID3D11Buffer *cb=r.cb.Get();ctx->PSSetConstantBuffers(13,1,&cb);
        ID3D11ShaderResourceView *depthSrv=valid_depth?cap.depth.Get():nullptr;
        ctx->PSSetShaderResources(0,1,&depthSrv);
        ctx->PSSetShader(r.shader.Get(),nullptr,0);
        issue(ctx);
        ctx->PSSetShader(stock.Get(),nullptr,0);
        ID3D11ShaderResourceView *previous=oldDepth.Get();ctx->PSSetShaderResources(0,1,&previous);
        ID3D11Buffer *previousCB=oldCB.Get();ctx->PSSetConstantBuffers(13,1,&previousCB);
    }
    if(++applied==1)log("[Rivals] First validated native VMB draw replaced.");
    return true;
}
bool draw(command_list *cmd,uint32_t v,uint32_t i,uint32_t start,uint32_t startInstance){
    return draw_impl(cmd,v,i,[&](ID3D11DeviceContext *ctx){ctx->DrawInstanced(v,i,start,startInstance);});
}
bool draw_indexed(command_list *cmd,uint32_t v,uint32_t i,uint32_t start,int32_t base,uint32_t startInstance){
    return draw_impl(cmd,v,i,[&](ID3D11DeviceContext *ctx){ctx->DrawIndexedInstanced(v,i,start,base,startInstance);});
}
void overlay(effect_runtime*){
    std::lock_guard<std::recursive_mutex> lock(mutex);
    ImGui::TextUnformatted("NFS Rivals Enhanced | VMB 2.0 EXP");
    if(ImGui::Combo("Motion Blur",&mode,"Original\0Off\0Vector 2.0\0Velocity debug\0Native mask debug\0"))
        reshade::set_config_value(nullptr,section,"Mode",mode);
    if(ImGui::Combo("Quality",&quality,"Performance (8)\0Quality (16)\0"))
        reshade::set_config_value(nullptr,section,"Quality",quality);
    if(ImGui::SliderInt("Intensity",&intensity,0,400,"%d%%"))reshade::set_config_value(nullptr,section,"Intensity",intensity);
    if(ImGui::SliderInt("Maximum shutter length (px)",&max_pixels,8,256))reshade::set_config_value(nullptr,section,"MaxPixels",max_pixels);
    if(ImGui::Checkbox("Respect native protection mask",&native_mask))reshade::set_config_value(nullptr,section,"NativeMask",native_mask);
    if(ImGui::Checkbox("Automatic vector rejection",&auto_flow))reshade::set_config_value(nullptr,section,"AutoFlow",auto_flow);
    if(ImGui::SliderInt("Optional depth rejection",&depth_rejection,0,100,"%d%%"))reshade::set_config_value(nullptr,section,"Depth",depth_rejection);
    ImGui::Text("Gen %u | native %u | applied %u | fallback %u",generated,matched,applied,fallback);
    ImGui::TextUnformatted("Camera-reprojected native vectors; object motion not yet confirmed.");
}
}
extern "C" __declspec(dllexport) const char *NAME="NFS Rivals Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Native VMB experimental replacement for NFS Rivals.";
extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon,HMODULE reshade_module){
    if(!reshade::register_addon(addon,reshade_module))return false;
    reshade::get_config_value(nullptr,section,"Mode",mode);mode=std::clamp(mode,0,4);
    reshade::get_config_value(nullptr,section,"Quality",quality);quality=std::clamp(quality,0,1);
    reshade::get_config_value(nullptr,section,"Intensity",intensity);intensity=std::clamp(intensity,0,400);
    reshade::get_config_value(nullptr,section,"MaxPixels",max_pixels);max_pixels=std::clamp(max_pixels,8,256);
    reshade::get_config_value(nullptr,section,"Depth",depth_rejection);depth_rejection=std::clamp(depth_rejection,0,100);
    reshade::get_config_value(nullptr,section,"NativeMask",native_mask);
    reshade::get_config_value(nullptr,section,"AutoFlow",auto_flow);
    reshade::register_event<Event::init_pipeline>(init_pipeline);
    reshade::register_event<Event::destroy_pipeline>(destroy_pipeline);
    reshade::register_event<Event::bind_pipeline>(bind_pipeline);
    reshade::register_event<Event::destroy_command_list>(destroy_cmd);
    reshade::register_event<Event::destroy_device>(destroy_device);
    reshade::register_event<Event::draw>(draw);
    reshade::register_event<Event::draw_indexed>(draw_indexed);
    reshade::register_event<Event::reshade_present>(present);
    reshade::register_overlay("NFS Rivals Enhanced",overlay);
    log("[Rivals] Enhanced v0.1 VMB loaded; exact shader guards enabled.");
    return true;
}
extern "C" __declspec(dllexport) void AddonUninit(HMODULE addon,HMODULE reshade_module){
    reshade::unregister_overlay("NFS Rivals Enhanced",overlay);
    reshade::unregister_event<Event::init_pipeline>(init_pipeline);
    reshade::unregister_event<Event::destroy_pipeline>(destroy_pipeline);
    reshade::unregister_event<Event::bind_pipeline>(bind_pipeline);
    reshade::unregister_event<Event::destroy_command_list>(destroy_cmd);
    reshade::unregister_event<Event::destroy_device>(destroy_device);
    reshade::unregister_event<Event::draw>(draw);
    reshade::unregister_event<Event::draw_indexed>(draw_indexed);
    reshade::unregister_event<Event::reshade_present>(present);
    captured.clear();resources.clear();bound.clear();known.clear();
    reshade::unregister_addon(addon,reshade_module);
}
