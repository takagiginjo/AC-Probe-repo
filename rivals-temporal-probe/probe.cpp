// Read-only, short D3D11 temporal input survey. No game shader replacement.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_1.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <reshade.hpp>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
using namespace reshade::api;
using Microsoft::WRL::ComPtr;
using Event=reshade::addon_event;
extern "C" __declspec(dllexport) const char *NAME="Rivals Temporal Input Probe";
extern "C" __declspec(dllexport) const char *DESCRIPTION="F8: capture projection/temporal constants for eight frames (diagnostic only).";
namespace {
struct VS {
    uint32_t hash=0;std::vector<uint8_t> code;
    bool reflected=false;int viewSlot=-1;unsigned viewBytes=0;int worldSlot=-1;unsigned worldBytes=0;
};
struct Snapshot {
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11Buffer> staging;
    std::string label;unsigned first=0,count=0,bytes=0;
};
std::recursive_mutex mutex;
std::atomic<bool> active{false};
std::unordered_map<uint64_t,VS> vertex;
std::unordered_map<uint64_t,uint32_t> pixel;
std::set<uint32_t> logged;
std::vector<Snapshot> pending;
size_t cached=0;
unsigned capture=0,frame=0,geometrySamples=0,reflectionCount=0,screenW=0,screenH=0;
bool wasDown=false,gotGenerator=false,gotAO=false,gotGeneratorVS=false;
FILE *logfile=nullptr;
void log(const char *fmt,...){
 if(!logfile)return;
 va_list a;va_start(a,fmt);vfprintf(logfile,fmt,a);va_end(a);fputc('\n',logfile);
}
uint32_t hash(const void *code,size_t n){
 auto b=static_cast<const uint8_t*>(code);uint32_t h=2166136261u;
 for(size_t i=0;i<n;i++)h=(h^b[i])*16777619u;return h;
}
std::string lower(const char *s){
 std::string a=s?s:"";for(char &c:a)c=static_cast<char>(std::tolower(static_cast<unsigned char>(c)));return a;
}
bool contains(const std::string &s,const char *t){return s.find(t)!=std::string::npos;}
bool relevant(const std::string &s){
 return contains(s,"proj")||contains(s,"view")||contains(s,"world")||contains(s,"previous")||
 contains(s,"prev")||contains(s,"jitter")||contains(s,"velocity")||contains(s,"motion")||
 contains(s,"bone")||contains(s,"transform")||contains(s,"matrix");
}
void init_pipeline(device *dev,pipeline_layout,uint32_t count,const pipeline_subobject *sub,pipeline p){
 if(dev->get_api()!=device_api::d3d11||!p.handle)return;
 std::lock_guard<std::recursive_mutex> lock(mutex);
 for(uint32_t i=0;i<count;i++){
  if(!sub[i].count||!sub[i].data)continue;
  auto t=sub[i].type;
  if(t!=pipeline_subobject_type::vertex_shader&&t!=pipeline_subobject_type::pixel_shader)continue;
  auto &d=*static_cast<const shader_desc*>(sub[i].data);if(!d.code||!d.code_size)continue;
  if(t==pipeline_subobject_type::pixel_shader){
   if(d.code_size==2036||d.code_size==6508){
    auto h=hash(d.code,d.code_size);
    if(h==0x974E2C81||h==0x8953300A)pixel[p.handle]=h;
   }
  }else {
   auto old=vertex.find(p.handle);if(old!=vertex.end()){cached-=old->second.code.size();vertex.erase(old);}
   VS v;v.hash=hash(d.code,d.code_size);
   if(d.code_size<=128ull*1024*1024-cached){auto b=static_cast<const uint8_t*>(d.code);v.code.assign(b,b+d.code_size);cached+=v.code.size();}
   vertex.emplace(p.handle,std::move(v));
  }
 }
}
void destroy_pipeline(device*,pipeline p){
 std::lock_guard<std::recursive_mutex> lock(mutex);
 auto v=vertex.find(p.handle);if(v!=vertex.end()){cached-=v->second.code.size();vertex.erase(v);}pixel.erase(p.handle);
}
void reflect(VS &v){
 if(v.reflected||v.code.empty()||reflectionCount>=160)return;
 v.reflected=true;++reflectionCount;
 ComPtr<ID3D11ShaderReflection> r;
 if(FAILED(D3DReflect(v.code.data(),v.code.size(),__uuidof(ID3D11ShaderReflection),reinterpret_cast<void**>(r.GetAddressOf()))))return;
 D3D11_SHADER_DESC sd{};if(FAILED(r->GetDesc(&sd)))return;
 log("VS %08X cbuffers=%u",v.hash,sd.ConstantBuffers);
 for(UINT i=0;i<sd.ConstantBuffers;i++){
  auto *cb=r->GetConstantBufferByIndex(i);D3D11_SHADER_BUFFER_DESC cbd{};
  if(!cb||FAILED(cb->GetDesc(&cbd)))continue;
  unsigned slot=99;
  for(UINT j=0;j<sd.BoundResources;j++){
   D3D11_SHADER_INPUT_BIND_DESC bd{};
   if(SUCCEEDED(r->GetResourceBindingDesc(j,&bd))&&bd.Type==D3D_SIT_CBUFFER&&bd.Name&&cbd.Name&&!strcmp(bd.Name,cbd.Name)){slot=bd.BindPoint;break;}
  }
  if(slot>=14)continue;
  bool projection=false;
  for(UINT j=0;j<cbd.Variables;j++){
   auto *var=cb->GetVariableByIndex(j);D3D11_SHADER_VARIABLE_DESC vd{};
   if(!var||FAILED(var->GetDesc(&vd)))continue;
   auto name=lower(vd.Name);
   if(contains(name,"projmatrix")||contains(name,"projectionmatrix")||contains(name,"viewproj"))projection=true;
   if(name=="worldmatrix"&&vd.Size==64&&cbd.Size<=4096){v.worldSlot=int(slot);v.worldBytes=cbd.Size;}
   if(relevant(name))log("  b%u %s %s offset=%u size=%u",slot,cbd.Name?cbd.Name:"?",vd.Name?vd.Name:"?",vd.StartOffset,vd.Size);
   auto *type=var->GetType();D3D11_SHADER_TYPE_DESC ty{};
   if(type&&SUCCEEDED(type->GetDesc(&ty)))for(UINT m=0;m<std::min(ty.Members,64u);m++){
     auto *mt=type->GetMemberTypeByIndex(m);D3D11_SHADER_TYPE_DESC md{};
     const char *mn=type->GetMemberTypeName(m);
     if(mt&&SUCCEEDED(mt->GetDesc(&md))&&relevant(lower(mn)))
       log("  b%u %s.%s offset=%u",slot,vd.Name?vd.Name:"?",mn?mn:"?",vd.StartOffset+md.Offset);
   }
  }
  if(projection&&cbd.Size>=64&&cbd.Size<=4096){v.viewSlot=int(slot);v.viewBytes=cbd.Size;}
 }
}
void snapshot(ID3D11DeviceContext *ctx,bool vs,unsigned slot,unsigned requested,const char *label){
 if(pending.size()>=10)return;
 ComPtr<ID3D11Buffer> source;ComPtr<ID3D11DeviceContext1> ctx1;
 UINT first=0,number=0;
 if(SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(ctx1.GetAddressOf())))){
   if(vs)ctx1->VSGetConstantBuffers1(slot,1,source.GetAddressOf(),&first,&number);
   else ctx1->PSGetConstantBuffers1(slot,1,source.GetAddressOf(),&first,&number);
 }else{
   if(vs)ctx->VSGetConstantBuffers(slot,1,source.GetAddressOf());else ctx->PSGetConstantBuffers(slot,1,source.GetAddressOf());
 }
 if(!source)return;
 D3D11_BUFFER_DESC bd{};source->GetDesc(&bd);
 if(!bd.ByteWidth||bd.ByteWidth>1024*1024||uint64_t(first)*16>=bd.ByteWidth)return;
 UINT available=bd.ByteWidth-first*16;
 if(number)available=std::min(available,number*16u);
 UINT bytes=std::min(std::min(requested,available),1024u);
 if(bytes<16)return;
 ComPtr<ID3D11Device> dev;ctx->GetDevice(dev.GetAddressOf());if(!dev)return;
 D3D11_BUFFER_DESC d{};d.ByteWidth=bd.ByteWidth;d.Usage=D3D11_USAGE_STAGING;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
 Snapshot snap;if(FAILED(dev->CreateBuffer(&d,nullptr,snap.staging.GetAddressOf())))return;
 ctx->CopyResource(snap.staging.Get(),source.Get());
 snap.ctx=ctx;snap.label=label;snap.first=first;snap.count=number;snap.bytes=bytes;
 pending.push_back(std::move(snap));
}
void describe(ID3D11Resource *r,const char *label,unsigned slot){
 if(!r)return;
 ComPtr<ID3D11Texture2D> t;if(FAILED(r->QueryInterface(IID_PPV_ARGS(t.GetAddressOf()))))return;
 D3D11_TEXTURE2D_DESC d{};t->GetDesc(&d);
 log("RESOURCE %s slot=%u ptr=%p size=%ux%u format=%u samples=%u array=%u",label,slot,r,d.Width,d.Height,unsigned(d.Format),d.SampleDesc.Count,d.ArraySize);
}
void targets(ID3D11DeviceContext *ctx,const char *label){
 ID3D11RenderTargetView *rt[8]{};ComPtr<ID3D11DepthStencilView> ds;
 ctx->OMGetRenderTargets(8,rt,ds.GetAddressOf());
 for(unsigned i=0;i<8;i++)if(rt[i]){ComPtr<ID3D11Resource> r;rt[i]->GetResource(r.GetAddressOf());describe(r.Get(),label,i);rt[i]->Release();}
 if(ds){ComPtr<ID3D11Resource> r;ds->GetResource(r.GetAddressOf());describe(r.Get(),"DEPTH",0);}
 ID3D11ShaderResourceView *srv[16]{};ctx->PSGetShaderResources(0,16,srv);
 for(unsigned i=0;i<16;i++)if(srv[i]){ComPtr<ID3D11Resource> r;srv[i]->GetResource(r.GetAddressOf());describe(r.Get(),"PS_INPUT",i);srv[i]->Release();}
}
void process(command_list *cmd,unsigned count){
 if(!active.load(std::memory_order_relaxed)||cmd->get_device()->get_api()!=device_api::d3d11)return;
 auto *ctx=reinterpret_cast<ID3D11DeviceContext*>(cmd->get_native());
 if(!ctx||ctx->GetType()!=D3D11_DEVICE_CONTEXT_IMMEDIATE)return;
 std::lock_guard<std::recursive_mutex> lock(mutex);
 if(!active.load())return;
 if(count==6||count==3){
  ComPtr<ID3D11PixelShader> ps;ctx->PSGetShader(ps.GetAddressOf(),nullptr,nullptr);
  auto it=pixel.find(reinterpret_cast<uint64_t>(ps.Get()));
  if(it!=pixel.end()){
   if(it->second==0x974E2C81&&!gotGenerator){
    gotGenerator=true;targets(ctx,"VELOCITY_OUTPUT");snapshot(ctx,false,0,288,"velocity_generator_PS_b0");
   }
   if(it->second==0x974E2C81&&!gotGeneratorVS){
    gotGeneratorVS=true;snapshot(ctx,true,0,288,"velocity_generator_VS_b0");
   }
   if(it->second==0x8953300A&&!gotAO){gotAO=true;targets(ctx,"AO_OUTPUT");snapshot(ctx,false,0,384,"temporal_AO_PS_b0");}
  }
 }
 if(count<12)return;
 // Ignore the small orthographic shadow atlas and unrelated fullscreen work.
 UINT vpCount=1;D3D11_VIEWPORT vp{};ctx->RSGetViewports(&vpCount,&vp);
 if(vpCount!=1||vp.Width<960||vp.Height<540||vp.TopLeftX!=0||vp.TopLeftY!=0||vp.Width/vp.Height<1.45f||vp.Width/vp.Height>3.0f)return;
 ComPtr<ID3D11DepthStencilView> dsv;ctx->OMGetRenderTargets(0,nullptr,dsv.GetAddressOf());if(!dsv)return;
 ComPtr<ID3D11Resource> dr;dsv->GetResource(dr.GetAddressOf());ComPtr<ID3D11Texture2D> depth;
 if(!dr||FAILED(dr.As(&depth)))return;
 D3D11_TEXTURE2D_DESC dd{};depth->GetDesc(&dd);
 if(dd.Width!=UINT(vp.Width)||dd.Height!=UINT(vp.Height)||dd.ArraySize!=1)return;
 if(screenW&&screenH&&(dd.Width!=screenW||dd.Height!=screenH))return;
 ComPtr<ID3D11VertexShader> shader;ctx->VSGetShader(shader.GetAddressOf(),nullptr,nullptr);
 auto v=vertex.find(reinterpret_cast<uint64_t>(shader.Get()));if(v==vertex.end())return;
 if(!v->second.reflected&&reflectionCount<160)reflect(v->second);
 if(v->second.viewSlot>=0&&geometrySamples<2&&logged.insert(v->second.hash).second){
  char name[80];snprintf(name,sizeof(name),"geometry_VS_%08X_b%d",v->second.hash,v->second.viewSlot);
  ++geometrySamples;targets(ctx,"GEOMETRY_OUTPUT");log("MAIN_GEOMETRY viewport=%ux%u draw=%u hash=%08X",UINT(vp.Width),UINT(vp.Height),count,v->second.hash);
  snapshot(ctx,true,unsigned(v->second.viewSlot),v->second.viewBytes,name);
  if(v->second.worldSlot>=0&&v->second.worldSlot!=v->second.viewSlot){snprintf(name,sizeof(name),"geometry_world_VS_%08X_b%d",v->second.hash,v->second.worldSlot);snapshot(ctx,true,unsigned(v->second.worldSlot),v->second.worldBytes,name);}
 }
}
bool draw(command_list *cmd,uint32_t n,uint32_t,uint32_t,uint32_t){process(cmd,n);return false;}
bool draw_indexed(command_list *cmd,uint32_t n,uint32_t,uint32_t,int32_t,uint32_t){process(cmd,n);return false;}
void finish_frame(){
 for(auto &s:pending){
  D3D11_MAPPED_SUBRESOURCE map{};
  if(FAILED(s.ctx->Map(s.staging.Get(),0,D3D11_MAP_READ,0,&map))){log("MAP_FAILED %s",s.label.c_str());continue;}
  log("CB capture=%u frame=%u %s firstConstant=%u numConstants=%u readBytes=%u",capture,frame,s.label.c_str(),s.first,s.count,s.bytes);
  const auto *p=static_cast<const uint8_t*>(map.pData)+s.first*16;
  for(unsigned i=0;i+16<=s.bytes;i+=16){float f[4];memcpy(f,p+i,16);log(" %03u: %.9g %.9g %.9g %.9g",i,f[0],f[1],f[2],f[3]);}
  s.ctx->Unmap(s.staging.Get(),0);
 }
 pending.clear();
 log("FRAME_END capture=%u frame=%u velocity=%d ao=%d geometry=%u",capture,frame,gotGenerator,gotAO,geometrySamples);
 ++frame;gotGenerator=gotAO=gotGeneratorVS=false;geometrySamples=0;logged.clear();
 if(frame==8){active.store(false);log("TEMPORAL_CAPTURE_COMPLETE %u",capture);}
 if(logfile)fflush(logfile);
}
void present(effect_runtime *rt){
 if(!rt||rt->get_device()->get_api()!=device_api::d3d11)return;
 bool key=(GetAsyncKeyState(VK_F8)&0x8000)!=0;
 std::lock_guard<std::recursive_mutex> lock(mutex);
 if(active.load())finish_frame();
 if(key&&!wasDown&&!active.load()){
  rt->get_screenshot_width_and_height(&screenW,&screenH);
  log("DISPLAY %ux%u",screenW,screenH);
  ++capture;frame=geometrySamples=reflectionCount=0;logged.clear();pending.clear();
  gotGenerator=gotAO=gotGeneratorVS=false;
  for(auto &v:vertex){v.second.reflected=false;v.second.viewSlot=-1;v.second.viewBytes=0;v.second.worldSlot=-1;v.second.worldBytes=0;}
  log("TEMPORAL_CAPTURE_BEGIN %u cachedVS=%zu bytes=%zu",capture,vertex.size(),cached);if(logfile)fflush(logfile);
  active.store(true);
 }
 wasDown=key;
}
void open(HMODULE mod){
 wchar_t path[MAX_PATH]{};DWORD n=GetModuleFileNameW(mod,path,MAX_PATH);if(!n||n>=MAX_PATH)return;
 std::wstring p(path,n);auto dot=p.find_last_of(L'.');if(dot!=std::wstring::npos)p.resize(dot);
 logfile=_wfopen((p+L".log").c_str(),L"w");
 log("Rivals Temporal Input Probe v0.3 (full-resolution resource survey) | F8 captures eight frames | no rendering changes");if(logfile)fflush(logfile);
}
}
BOOL APIENTRY DllMain(HMODULE mod,DWORD reason,LPVOID){
 if(reason==DLL_PROCESS_ATTACH){
  if(!reshade::register_addon(mod))return FALSE;open(mod);
  reshade::register_event<Event::init_pipeline>(init_pipeline);
  reshade::register_event<Event::destroy_pipeline>(destroy_pipeline);
  reshade::register_event<Event::draw>(draw);
  reshade::register_event<Event::draw_indexed>(draw_indexed);
  reshade::register_event<Event::reshade_present>(present);
 }else if(reason==DLL_PROCESS_DETACH){
  active.store(false);reshade::unregister_addon(mod);pending.clear();if(logfile){fclose(logfile);logfile=nullptr;}
 }
 return TRUE;
}
