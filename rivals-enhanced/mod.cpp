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
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include "blur_shader.hpp"
#include "tone_shader.hpp"

using namespace reshade::api;
using Microsoft::WRL::ComPtr;
using Event=reshade::addon_event;
namespace {
constexpr char section[]="NFSRivalsEnhanced";
enum Kind {none,generator,consumer,tonemap,fxaa};
enum Mode {original,off,vector_blur,velocity_view,mask_view};
struct Controls {
    float strength,maxPixels,sampleCount,mode,nativeMask,autoFlow,depthReject,haveDepth;
    float shutterSoftness,lengthScale,unused0,unused1;
};
static_assert(sizeof(Controls)==48);
struct ToneControls { float exposureEV,contrast,shadows,highlights,saturation,gamma,warmth,chromaticPixels;
    float shoulder,displayEncoded,pad0,pad1; };
static_assert(sizeof(ToneControls)==48);
struct Resources {
    ComPtr<ID3D11PixelShader> shader;
    ComPtr<ID3D11Buffer> cb;
    bool attempted=false;
    bool toneAttempted=false;
    bool gradedThisFrame=false;
    ComPtr<ID3D11PixelShader> toneShader;
    ComPtr<ID3D11Buffer> toneCB;
    ComPtr<ID3D11Texture2D> toneTexture;
    ComPtr<ID3D11RenderTargetView> toneRTV;
    ComPtr<ID3D11ShaderResourceView> toneSRV;
    UINT toneWidth=0,toneHeight=0;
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
int mode=vector_blur,intensity=100,max_pixels=96,quality=1,depth_rejection=0;
int native_rejection=10,flow_rejection=25,shutter_softness=55,length_scale=100;
bool tone_enabled=true;
int exposure=0,contrast=0,shadows=0,highlights=0,saturation=100,gamma=100,warmth=0,ca=0,shoulder=0;
int panel=1; // make lighting controls immediately visible on first startup
const char *toneStatus="waiting for scene pass";
unsigned generated=0,matched=0,applied=0,fallback=0,toneMatched=0,toneApplied=0,toneFallback=0,fxaaMatched=0,fxaaApplied=0;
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
      if(!s.code||(s.code_size!=2036&&s.code_size!=4844&&s.code_size!=4996&&s.code_size!=4612&&s.code_size!=4864&&s.code_size!=6492))continue;
      auto h=hash(s.code,s.code_size);
      Kind k=(s.code_size==2036&&h==0x974E2C81)?generator:(s.code_size==4844&&h==0x9AFA3EC0)?consumer:
           ((s.code_size==4996&&h==0x470BA25C)||(s.code_size==4612&&h==0x8DFB15EC)||(s.code_size==4864&&h==0xB2F2A291))?tonemap:(s.code_size==6492&&h==0xE913A4A5)?fxaa:none;
      if(k!=none){std::lock_guard<std::recursive_mutex> lock(mutex);known[p.handle]=k;log(k==generator?"[Rivals] Native velocity generator matched.":k==consumer?"[Rivals] Native motion blur matched.":k==tonemap?"[Rivals] Native tone variant matched.":"[Rivals] Native pre-HUD FXAA matched.");}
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
    auto it=resources.find(rt->get_device());if(it!=resources.end())it->second.gradedThisFrame=false;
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
bool grade_active(){
    return tone_enabled&&(exposure||contrast||shadows||highlights||saturation!=100||gamma!=100||warmth||ca||shoulder);
}
bool prepare_tone(device *dev,ID3D11DeviceContext *ctx,UINT w,UINT h){
    auto &r=resources[dev];
    ComPtr<ID3D11Device> native;ctx->GetDevice(native.GetAddressOf());if(!native)return false;
    Inside internal;
    if(!r.toneAttempted){
        r.toneAttempted=true;
        ComPtr<ID3DBlob> code,error;
        if(FAILED(D3DCompile(kToneShader,strlen(kToneShader),"RivalsTone",nullptr,nullptr,"gradePS","ps_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3,0,code.GetAddressOf(),error.GetAddressOf()))){
            log("[Rivals] Tone shader compile failed; native tonemapping retained.");
            if(error)log(static_cast<const char*>(error->GetBufferPointer()));return false;
        }
        if(FAILED(native->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,r.toneShader.GetAddressOf())))return false;
        D3D11_BUFFER_DESC d{};d.ByteWidth=sizeof(ToneControls);d.Usage=D3D11_USAGE_DEFAULT;d.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        if(FAILED(native->CreateBuffer(&d,nullptr,r.toneCB.GetAddressOf())))r.toneShader.Reset();
    }
    if(!r.toneShader||!r.toneCB)return false;
    if(r.toneWidth==w&&r.toneHeight==h&&r.toneRTV&&r.toneSRV)return true;
    r.toneRTV.Reset();r.toneSRV.Reset();r.toneTexture.Reset();r.toneWidth=r.toneHeight=0;
    D3D11_TEXTURE2D_DESC d{};d.Width=w;d.Height=h;d.MipLevels=1;d.ArraySize=1;
    d.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;d.SampleDesc.Count=1;d.Usage=D3D11_USAGE_DEFAULT;
    d.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
    if(FAILED(native->CreateTexture2D(&d,nullptr,r.toneTexture.GetAddressOf()))||
       FAILED(native->CreateRenderTargetView(r.toneTexture.Get(),nullptr,r.toneRTV.GetAddressOf()))||
       FAILED(native->CreateShaderResourceView(r.toneTexture.Get(),nullptr,r.toneSRV.GetAddressOf())))return false;
    r.toneWidth=w;r.toneHeight=h;return true;
}
template<class F> bool apply_tone(command_list *cmd,ID3D11DeviceContext *ctx,ID3D11PixelShader *stock,
    ID3D11RenderTargetView *rtv,ID3D11DepthStencilView *dsv,ID3D11Resource *target,const D3D11_TEXTURE2D_DESC &td,bool ldr,F issue){
    if(ldr)++fxaaMatched;else ++toneMatched;
    if(!grade_active()){toneStatus="neutral / disabled";return false;}
    auto &state=resources[cmd->get_device()];
    if(state.gradedThisFrame)return false;
    ComPtr<ID3D11ShaderResourceView> source;ctx->PSGetShaderResources(0,1,source.GetAddressOf());
    auto sr=resource(source.Get());D3D11_TEXTURE2D_DESC sd{};
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};if(source)source->GetDesc(&sv);
    D3D11_RENDER_TARGET_VIEW_DESC tv{};if(rtv)rtv->GetDesc(&tv);
    const auto isLdr=[](DXGI_FORMAT f){return f==DXGI_FORMAT_R8G8B8A8_UNORM||f==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB||f==DXGI_FORMAT_B8G8R8A8_UNORM||f==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB||f==DXGI_FORMAT_R10G10B10A2_UNORM;};
    const auto isHdr=[](DXGI_FORMAT f){return f==DXGI_FORMAT_R16G16B16A16_FLOAT||f==DXGI_FORMAT_R11G11B10_FLOAT;};
    const auto reject=[&](const char *reason){
        if(toneFallback==0){char msg[256];snprintf(msg,sizeof(msg),"[Rivals] Grade fallback: %s | input view %u %ux%u output view %u %ux%u",reason,unsigned(sv.Format),sd.Width,sd.Height,unsigned(tv.Format),td.Width,td.Height);log(msg);}
        ++toneFallback;toneStatus=reason;return false;};
    if(!sr||sr.Get()==target||!desc(sr.Get(),sd)||!dims(sd,td))return reject("scene resource or dimensions mismatch");
    if(sv.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE2D||sv.Texture2D.MostDetailedMip!=0||tv.ViewDimension!=D3D11_RTV_DIMENSION_TEXTURE2D||tv.Texture2D.MipSlice!=0)
        return reject("unexpected scene view or mip");
    if(!(ldr?isLdr(sv.Format):isHdr(sv.Format))||!(isLdr(tv.Format)||isHdr(tv.Format)))
        return reject("unexpected scene view format");
    // Exact fullscreen viewport and single output only. Leave any unexpected state stock.
    UINT n=1;D3D11_VIEWPORT vp{};ctx->RSGetViewports(&n,&vp);
    if(n!=1||vp.TopLeftX!=0||vp.TopLeftY!=0||vp.Width!=float(td.Width)||vp.Height!=float(td.Height))return reject("viewport mismatch");
    ID3D11RenderTargetView *extra[8]{};ctx->OMGetRenderTargets(8,extra,nullptr);
    bool other=false;for(unsigned i=0;i<8;i++)if(extra[i]){if(i)other=true;extra[i]->Release();}
    if(other||!prepare_tone(cmd->get_device(),ctx,td.Width,td.Height))return reject("extra render targets or shader resources unavailable");
    auto &r=resources[cmd->get_device()];
    ToneControls c{exposure*0.01f,contrast*0.01f,shadows*0.01f,highlights*0.01f,
                   saturation*0.01f,gamma*0.01f,warmth*0.01f,ca*0.1f,shoulder*0.01f,
                   (ldr&&sv.Format!=DXGI_FORMAT_R8G8B8A8_UNORM_SRGB&&sv.Format!=DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)?1.f:0.f,0,0};
    ComPtr<ID3D11Buffer> prevCB;ctx->PSGetConstantBuffers(13,1,prevCB.GetAddressOf());
    ComPtr<ID3D11BlendState> blend;FLOAT factor[4]{};UINT mask=0;ctx->OMGetBlendState(blend.GetAddressOf(),factor,&mask);
    ComPtr<ID3D11DepthStencilState> depthState;UINT stencilRef=0;ctx->OMGetDepthStencilState(depthState.GetAddressOf(),&stencilRef);
    {
        Inside internal;
        ctx->UpdateSubresource(r.toneCB.Get(),0,nullptr,&c,0,0);
        ID3D11RenderTargetView *scratch=r.toneRTV.Get();ctx->OMSetRenderTargets(1,&scratch,nullptr);
        const FLOAT white[4]={1,1,1,1};ctx->OMSetBlendState(nullptr,white,0xffffffffu);
        ctx->OMSetDepthStencilState(nullptr,0);
        ID3D11Buffer *cb=r.toneCB.Get();ctx->PSSetConstantBuffers(13,1,&cb);
        ctx->PSSetShader(r.toneShader.Get(),nullptr,0);
        // Use the game's existing verified fullscreen draw; no backbuffer or HUD touched.
        issue(ctx);
        ctx->OMSetRenderTargets(1,&rtv,dsv);
        ctx->OMSetBlendState(blend.Get(),factor,mask);
        ctx->OMSetDepthStencilState(depthState.Get(),stencilRef);
        ctx->PSSetShader(stock,nullptr,0);
        ID3D11Buffer *old=prevCB.Get();ctx->PSSetConstantBuffers(13,1,&old);
        ID3D11ShaderResourceView *graded=r.toneSRV.Get();ctx->PSSetShaderResources(0,1,&graded);
        issue(ctx);
        ID3D11ShaderResourceView *originalInput=source.Get();ctx->PSSetShaderResources(0,1,&originalInput);
    }
    state.gradedThisFrame=true;
    if(ldr){toneStatus="active: pre-FXAA display grade";if(++fxaaApplied==1)log("[Rivals] Pre-FXAA fallback grade/CA applied.");}
    else{toneStatus="active: native HDR grade";if(++toneApplied==1)log("[Rivals] Native pre-tonemap grade/CA applied.");}
    return true;
}

template<class F> bool draw_impl(command_list *cmd,uint32_t count,uint32_t instances,F issue){
    if(inside||(count!=6&&count!=3)||instances!=1||cmd->get_device()->get_api()!=device_api::d3d11)return false;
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
    if(k->second==tonemap||k->second==fxaa)return apply_tone(cmd,ctx,stock.Get(),rtv.Get(),dsv.Get(),target.Get(),td,k->second==fxaa,issue);
    if(count!=6)return false;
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
                      native_rejection*0.01f,flow_rejection*0.01f,depth_rejection*0.01f,valid_depth?1.f:0.f,
                      shutter_softness*0.01f,length_scale*0.01f,0,0};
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
    ImGui::TextUnformatted("NFS Rivals Enhanced v0.3");
    ImGui::Combo("Settings page",&panel,"Motion Blur\0Lighting / Tonemapping / CA\0");
    if(panel==0){
    if(ImGui::Combo("Motion Blur",&mode,"Original\0Off\0Vector 2.0\0Velocity debug\0Native mask debug\0"))
        reshade::set_config_value(nullptr,section,"Mode",mode);
    if(ImGui::Combo("Quality",&quality,"Performance (8)\0Quality (16)\0"))
        reshade::set_config_value(nullptr,section,"QualityV3",quality);
    if(ImGui::SliderInt("Intensity",&intensity,0,400,"%d%%"))reshade::set_config_value(nullptr,section,"Intensity",intensity);
    if(ImGui::SliderInt("Maximum shutter length (px)",&max_pixels,8,256))reshade::set_config_value(nullptr,section,"MaxPixels",max_pixels);
    if(ImGui::SliderInt("Native mask rejection",&native_rejection,0,100,"%d%%"))reshade::set_config_value(nullptr,section,"NativeRejectionV3",native_rejection);
    if(ImGui::SliderInt("Automatic vector rejection",&flow_rejection,0,100,"%d%%"))reshade::set_config_value(nullptr,section,"FlowRejectionV3",flow_rejection);
    if(ImGui::SliderInt("Shutter softness",&shutter_softness,0,100,"%d%%"))reshade::set_config_value(nullptr,section,"ShutterSoftnessV3",shutter_softness);
    if(ImGui::SliderInt("Shutter length",&length_scale,25,250,"%d%%"))reshade::set_config_value(nullptr,section,"LengthScale",length_scale);
    if(ImGui::SliderInt("Optional depth rejection",&depth_rejection,0,100,"%d%%"))reshade::set_config_value(nullptr,section,"Depth",depth_rejection);
    ImGui::Text("Gen %u | native %u | applied %u | fallback %u",generated,matched,applied,fallback);
    ImGui::TextUnformatted("Camera-reprojected native vectors; object motion not yet confirmed.");
        if(ImGui::Button("Reset VMB v0.3 defaults")){
        native_rejection=10;flow_rejection=25;depth_rejection=0;shutter_softness=55;quality=1;length_scale=100;
        reshade::set_config_value(nullptr,section,"NativeRejectionV3",native_rejection);reshade::set_config_value(nullptr,section,"FlowRejectionV3",flow_rejection);
        reshade::set_config_value(nullptr,section,"Depth",depth_rejection);reshade::set_config_value(nullptr,section,"ShutterSoftnessV3",shutter_softness);
        reshade::set_config_value(nullptr,section,"QualityV3",quality);reshade::set_config_value(nullptr,section,"LengthScale",length_scale);
    }
    }else{
    ImGui::Text("Grade: %s",toneStatus);
    ImGui::Text("HDR %u/%u | FXAA %u/%u",toneApplied,toneMatched,fxaaApplied,fxaaMatched);
    if(ImGui::Checkbox("Enable scene grading + CA",&tone_enabled))reshade::set_config_value(nullptr,section,"ToneEnabled",tone_enabled);
    if(ImGui::SliderInt("Exposure (0.01 EV)",&exposure,-300,300))reshade::set_config_value(nullptr,section,"Exposure",exposure);
    if(ImGui::SliderInt("Contrast",&contrast,-100,100,"%d%%"))reshade::set_config_value(nullptr,section,"Contrast",contrast);
    if(ImGui::SliderInt("Shadows",&shadows,-100,100,"%d%%"))reshade::set_config_value(nullptr,section,"Shadows",shadows);
    if(ImGui::SliderInt("Highlights",&highlights,-100,100,"%d%%"))reshade::set_config_value(nullptr,section,"Highlights",highlights);
    if(ImGui::SliderInt("Saturation",&saturation,0,200,"%d%%"))reshade::set_config_value(nullptr,section,"Saturation",saturation);
    if(ImGui::SliderInt("Gamma",&gamma,60,160,"%d%%"))reshade::set_config_value(nullptr,section,"Gamma",gamma);
    if(ImGui::SliderInt("Temperature",&warmth,-100,100,"%d%%"))reshade::set_config_value(nullptr,section,"Warmth",warmth);
    if(ImGui::SliderInt("Tone shoulder",&shoulder,0,100,"%d%%"))reshade::set_config_value(nullptr,section,"Shoulder",shoulder);
    if(ImGui::SliderInt("Chromatic aberration (0.1 pixel)",&ca,0,50))reshade::set_config_value(nullptr,section,"CA",ca);
    if(ImGui::Button("Reset lighting and CA")){
        exposure=contrast=shadows=highlights=warmth=ca=shoulder=0;saturation=gamma=100;
        reshade::set_config_value(nullptr,section,"Exposure",exposure);reshade::set_config_value(nullptr,section,"Contrast",contrast);
        reshade::set_config_value(nullptr,section,"Shadows",shadows);reshade::set_config_value(nullptr,section,"Highlights",highlights);
        reshade::set_config_value(nullptr,section,"Saturation",saturation);reshade::set_config_value(nullptr,section,"Gamma",gamma);
        reshade::set_config_value(nullptr,section,"Warmth",warmth);reshade::set_config_value(nullptr,section,"CA",ca);reshade::set_config_value(nullptr,section,"Shoulder",shoulder);
    }
    ImGui::Text("Grade fallback count %u",toneFallback);
    }
}
}
extern "C" __declspec(dllexport) const char *NAME="NFS Rivals Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Rivals v0.3: VMB, HDR grade and pre-FXAA fallback, CA.";
extern "C" __declspec(dllexport) bool AddonInit(HMODULE addon,HMODULE reshade_module){
    if(!reshade::register_addon(addon,reshade_module))return false;
    reshade::get_config_value(nullptr,section,"Mode",mode);mode=std::clamp(mode,0,4);
    reshade::get_config_value(nullptr,section,"QualityV3",quality);quality=std::clamp(quality,0,1);
    reshade::get_config_value(nullptr,section,"Intensity",intensity);intensity=std::clamp(intensity,0,400);
    reshade::get_config_value(nullptr,section,"MaxPixels",max_pixels);max_pixels=std::clamp(max_pixels,8,256);
    reshade::get_config_value(nullptr,section,"Depth",depth_rejection);depth_rejection=std::clamp(depth_rejection,0,100);
    // Migrate old disabled protection/rejection settings without carrying over the former binary full-strength default.
    bool oldMask=true,oldFlow=true;reshade::get_config_value(nullptr,section,"NativeMask",oldMask);reshade::get_config_value(nullptr,section,"AutoFlow",oldFlow);
    if(!oldMask)native_rejection=0;if(!oldFlow)flow_rejection=0;
    reshade::get_config_value(nullptr,section,"NativeRejectionV3",native_rejection);native_rejection=std::clamp(native_rejection,0,100);
    reshade::get_config_value(nullptr,section,"FlowRejectionV3",flow_rejection);flow_rejection=std::clamp(flow_rejection,0,100);
    reshade::get_config_value(nullptr,section,"ShutterSoftnessV3",shutter_softness);shutter_softness=std::clamp(shutter_softness,0,100);
    reshade::get_config_value(nullptr,section,"LengthScale",length_scale);length_scale=std::clamp(length_scale,25,250);
    reshade::get_config_value(nullptr,section,"ToneEnabled",tone_enabled);
    reshade::get_config_value(nullptr,section,"Exposure",exposure);exposure=std::clamp(exposure,-300,300);
    reshade::get_config_value(nullptr,section,"Contrast",contrast);contrast=std::clamp(contrast,-100,100);
    reshade::get_config_value(nullptr,section,"Shadows",shadows);shadows=std::clamp(shadows,-100,100);
    reshade::get_config_value(nullptr,section,"Highlights",highlights);highlights=std::clamp(highlights,-100,100);
    reshade::get_config_value(nullptr,section,"Saturation",saturation);saturation=std::clamp(saturation,0,200);
    reshade::get_config_value(nullptr,section,"Gamma",gamma);gamma=std::clamp(gamma,60,160);
    reshade::get_config_value(nullptr,section,"Warmth",warmth);warmth=std::clamp(warmth,-100,100);
    reshade::get_config_value(nullptr,section,"CA",ca);ca=std::clamp(ca,0,50);
    reshade::get_config_value(nullptr,section,"Shoulder",shoulder);shoulder=std::clamp(shoulder,0,100);
    reshade::register_event<Event::init_pipeline>(init_pipeline);
    reshade::register_event<Event::destroy_pipeline>(destroy_pipeline);
    reshade::register_event<Event::bind_pipeline>(bind_pipeline);
    reshade::register_event<Event::destroy_command_list>(destroy_cmd);
    reshade::register_event<Event::destroy_device>(destroy_device);
    reshade::register_event<Event::draw>(draw);
    reshade::register_event<Event::draw_indexed>(draw_indexed);
    reshade::register_event<Event::reshade_present>(present);
    reshade::register_overlay("NFS Rivals Enhanced",overlay);
    log("[Rivals] Enhanced v0.3 VMB + HDR/FXAA grade loaded; lighting page first.");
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
