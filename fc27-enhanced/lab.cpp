#include <windows.h>
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <string>
#include <d3dcompiler.h>
#include <cstring>
using namespace reshade::api;
extern "C" __declspec(dllexport) const char *NAME="FC27 Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Lightweight display-color validation (HUD may be affected)";
static std::mutex mx;
static FILE* legion_log=nullptr;
static bool enabled=false;
static unsigned frame=0,callbacks=0,applied=0,blocked=0,present_fallbacks=0;
static std::unordered_map<effect_runtime*,unsigned> begin_frame;
static std::unordered_map<effect_runtime*,std::unordered_map<uint64_t,resource_view>> present_rtvs;
struct GraphicsSettings{
 float bloom=0,threshold=.75f,radius=6,ca=0;
 float vignette=0,exposure=0,contrast=1,saturation=1;
 float temperature=0,lighting=1,width=1920,height=1080;
 float hdr=0,pad0=0,pad1=0,pad2=0;
};
static_assert(sizeof(GraphicsSettings)==16*sizeof(float),"HLSL constant layout");
static GraphicsSettings settings;
static const char* shader_source=R"HLSL(
cbuffer Settings:register(b0){
 float bloom,threshold,radius,ca;
 float vignette,exposure,contrast,saturation;
 float temperature,lighting,width,height;
 float hdr,pad0,pad1,pad2;
};
Texture2D<float4> Scene:register(t0);
float4 VS(uint id:SV_VertexID):SV_Position{
 return float4(id==2?3:-1,id==1?-3:1,0,1);
}
float3 color(float2 uv){int2 p=int2(saturate(uv)*float2(width,height));p=clamp(p,int2(0,0),int2(width-1,height-1));return Scene.Load(int3(p,0)).rgb;}
float4 PS(float4 pos:SV_Position):SV_Target{
 float2 uv=pos.xy/float2(width,height),px=1/float2(width,height);
 float2 radial=uv-.5;float3 col=color(uv);
 if(ca>0){float2 off=radial*px*ca*2;col.r=color(uv+off).r;col.b=color(uv-off).b;}
 if(bloom>0){
 float3 glow=0;float cutoff=threshold*.65;float knee=max(.08,cutoff*.5);
 [unroll]for(int j=0;j<8;j++){
 float a=6.2831853*j/8;float2 o=float2(cos(a),sin(a))*px*radius;
 float3 c=max(color(uv+o),0);float peak=max(c.r,max(c.g,c.b));
 float soft=saturate((peak-cutoff+knee)/(2*knee));
 float contribution=max(peak-cutoff,soft*soft*knee)/max(peak,.001);
 glow+=c*saturate(contribution);}
 col+=glow*(bloom*.25);}
 col*=exp2(exposure)*lighting;col=(col-.5)*contrast+.5;
 float lum=dot(col,float3(.2126,.7152,.0722));col=lerp(lum.xxx,col,saturation);
 col*=float3(1+temperature*.12,1,1-temperature*.12);
 col*=1-vignette*smoothstep(.25,.7,length(radial));
 return float4(hdr>.5?max(col,0):saturate(col),Scene.Load(int3(int2(pos.xy),0)).a);
}
)HLSL";
struct Native{device*d=nullptr;pipeline_layout layout={0};pipeline pipe={0};resource copy={0};resource_view srv={0};format fmt=format::unknown,resource_fmt=format::unknown;uint32_t width=0,height=0;bool failed=false;};
static std::unordered_map<effect_runtime*,Native> native_targets;
static const char* native_status="Disabled: enable display-color test";
static bool create_native(Native&x,device*d,format fmt,const resource_desc&desc){
 x.d=d;x.fmt=fmt;x.resource_fmt=desc.texture.format;x.width=desc.texture.width;x.height=desc.texture.height;
 constant_range cr{};cr.count=16;cr.visibility=shader_stage::pixel;
 descriptor_range dr{};dr.count=1;dr.type=descriptor_type::shader_resource_view;dr.visibility=shader_stage::pixel;
 pipeline_layout_param params[]={pipeline_layout_param(cr),pipeline_layout_param(dr)};
 if(!d->create_pipeline_layout(2,params,&x.layout))return false;
 ID3DBlob *vs=nullptr,*ps=nullptr,*err=nullptr;
 auto compile=[&](const char*entry,const char*profile,ID3DBlob**out){HRESULT hr=D3DCompile(shader_source,strlen(shader_source),nullptr,nullptr,nullptr,entry,profile,D3DCOMPILE_OPTIMIZATION_LEVEL3,0,out,&err);if(err){if(legion_log)fprintf(legion_log,"SHADER %s: %s\n",entry,(const char*)err->GetBufferPointer());err->Release();err=nullptr;}return SUCCEEDED(hr);};
 if(!compile("VS","vs_5_0",&vs)||!compile("PS","ps_5_0",&ps)){if(vs)vs->Release();if(ps)ps->Release();return false;}
 shader_desc v{},p{};v.code=vs->GetBufferPointer();v.code_size=vs->GetBufferSize();p.code=ps->GetBufferPointer();p.code_size=ps->GetBufferSize();
 blend_desc blend{};rasterizer_desc raster{};raster.cull_mode=cull_mode::none;depth_stencil_desc depth{};depth.depth_enable=false;depth.depth_write_mask=false;
 primitive_topology topology=primitive_topology::triangle_list;uint32_t one=1;
 pipeline_subobject sub[]={{pipeline_subobject_type::vertex_shader,1,&v},{pipeline_subobject_type::pixel_shader,1,&p},{pipeline_subobject_type::blend_state,1,&blend},{pipeline_subobject_type::rasterizer_state,1,&raster},{pipeline_subobject_type::depth_stencil_state,1,&depth},{pipeline_subobject_type::primitive_topology,1,&topology},{pipeline_subobject_type::render_target_formats,1,&fmt},{pipeline_subobject_type::sample_count,1,&one},{pipeline_subobject_type::viewport_count,1,&one}};
 bool ok=d->create_pipeline(x.layout,(uint32_t)(sizeof(sub)/sizeof(sub[0])),sub,&x.pipe);vs->Release();ps->Release();if(!ok)return false;
 resource_desc copy(desc.texture.width,desc.texture.height,1,1,desc.texture.format,1,memory_heap::default_,resource_usage::copy_dest|resource_usage::shader_resource);
 if(!d->create_resource(copy,nullptr,resource_usage::shader_resource,&x.copy))return false;
 return d->create_resource_view(x.copy,resource_usage::shader_resource,resource_view_desc(fmt),&x.srv);
}
static void release_native(Native&x){if(!x.d)return;if(x.srv.handle)x.d->destroy_resource_view(x.srv);if(x.copy.handle)x.d->destroy_resource(x.copy);if(x.pipe.handle)x.d->destroy_pipeline(x.pipe);if(x.layout.handle)x.d->destroy_pipeline_layout(x.layout);}


static bool neutral(const GraphicsSettings&s){return s.bloom==0&&s.ca==0&&s.vignette==0&&s.exposure==0&&s.contrast==1&&s.saturation==1&&s.temperature==0&&s.lighting==1;}
static void apply_color(effect_runtime*r,command_list*c,resource_view rtv,resource_usage target_state){
 if(!r||!c)return;auto*d=r->get_device();if(d->get_api()!=device_api::d3d12)return;
 if(!enabled){native_status="Disabled";return;}
 if(neutral(settings)){native_status="Enabled; all color controls neutral";return;}
 if(!rtv.handle){++blocked;native_status="No effect render target";return;}
 auto target=d->get_resource_from_view(rtv);if(!target.handle){++blocked;native_status="Cannot resolve effect render target";return;}
 auto desc=d->get_resource_desc(target);
 if(desc.type!=resource_type::texture_2d||desc.texture.samples!=1||desc.texture.levels!=1||desc.texture.depth_or_layers!=1){++blocked;native_status="Unsupported target shape";return;}
 auto fmt=d->get_resource_view_desc(rtv).format;
 if(fmt==format::unknown)fmt=format_to_default_typed(desc.texture.format);
 if(fmt!=format::r10g10b10a2_unorm&&fmt!=format::r8g8b8a8_unorm&&fmt!=format::b8g8r8a8_unorm&&fmt!=format::r16g16b16a16_float&&fmt!=format::r11g11b10_float){++blocked;native_status="Unsupported display format";return;}
 if(format_to_typeless(fmt)!=format_to_typeless(desc.texture.format)){++blocked;native_status="Incompatible display format";return;}
 auto&x=native_targets[r];
 if(x.d&&(x.d!=d||x.fmt!=fmt||x.resource_fmt!=desc.texture.format||x.width!=desc.texture.width||x.height!=desc.texture.height)){
  // Only synchronize when a runtime target changes, never per frame.
  r->get_command_queue()->wait_idle();release_native(x);x=Native{};
 }
 if(!x.pipe.handle&&!x.failed){if(!create_native(x,d,fmt,desc)){release_native(x);x=Native{};x.d=d;x.fmt=fmt;x.resource_fmt=desc.texture.format;x.width=desc.texture.width;x.height=desc.texture.height;x.failed=true;}}
 if(x.failed||!x.srv.handle){++blocked;native_status="Native pipeline creation failed; see log";return;}
 resource rr[]={target,x.copy};
 resource_usage before[]={target_state,resource_usage::shader_resource},after[]={resource_usage::copy_source,resource_usage::copy_dest},render[]={resource_usage::render_target,resource_usage::shader_resource};
 c->barrier(2,rr,before,after);c->copy_resource(target,x.copy);c->barrier(2,rr,after,render);
 c->bind_pipeline(pipeline_stage::all_graphics,x.pipe);
 c->bind_render_targets_and_depth_stencil(1,&rtv,{0});
 viewport v{};v.width=float(x.width);v.height=float(x.height);v.max_depth=1;
 rect sc{0,0,int32_t(x.width),int32_t(x.height)};c->bind_viewports(0,1,&v);c->bind_scissor_rects(0,1,&sc);
 c->bind_pipeline_state(dynamic_state::primitive_topology,uint32_t(primitive_topology::triangle_list));
 auto cfg=settings;cfg.width=float(x.width);cfg.height=float(x.height);cfg.hdr=(fmt==format::r16g16b16a16_float||fmt==format::r11g11b10_float)?1.f:0.f;
 descriptor_table_update u{};u.count=1;u.type=descriptor_type::shader_resource_view;u.descriptors=&x.srv;
 c->push_descriptors(shader_stage::pixel,x.layout,1,u);c->push_constants(shader_stage::pixel,x.layout,0,0,16,&cfg);c->draw(3,1,0,0);
 if(target_state!=resource_usage::render_target)c->barrier(target,resource_usage::render_target,target_state);
 ++applied;native_status=target_state==resource_usage::present?"Display-color applied (present fallback)":"Display-color pass applied";
 if(applied==1&&legion_log){fprintf(legion_log,"FIRST_APPLIED %ux%u fmt=%u\n",x.width,x.height,unsigned(fmt));fflush(legion_log);}
}
static void begin_effects(effect_runtime*r,command_list*c,resource_view rtv,resource_view){
 if(!r||!c||r->get_device()->get_api()!=device_api::d3d12)return;std::lock_guard<std::mutex>l(mx);++callbacks;
 if(begin_frame.count(r)&&begin_frame[r]==frame)return;begin_frame[r]=frame;apply_color(r,c,rtv,resource_usage::render_target);
}
static void destroy_runtime(effect_runtime*r){
 std::lock_guard<std::mutex>l(mx);auto i=native_targets.find(r);auto j=present_rtvs.find(r);
 if(i!=native_targets.end()||j!=present_rtvs.end()){r->get_command_queue()->wait_idle();if(i!=native_targets.end()){release_native(i->second);native_targets.erase(i);}if(j!=present_rtvs.end()){for(auto&v:j->second)if(v.second.handle)r->get_device()->destroy_resource_view(v.second);present_rtvs.erase(j);}}
 begin_frame.erase(r);
}
static void present(effect_runtime*r){
 if(!r||r->get_device()->get_api()!=device_api::d3d12)return;
 std::lock_guard<std::mutex>l(mx);
 // ReShade can skip begin_effects when no FX techniques are installed. Apply once in
 // present instead, on its immediate graphics command list, with PRESENT barriers.
 if(enabled&&!neutral(settings)&&(!begin_frame.count(r)||begin_frame[r]!=frame)){
 auto*d=r->get_device();auto target=r->get_current_back_buffer();if(target.handle){
 auto desc=d->get_resource_desc(target);if(desc.type==resource_type::texture_2d&&desc.texture.samples==1){
 auto&v=present_rtvs[r][target.handle];if(!v.handle){auto f=format_to_default_typed(desc.texture.format);if(!d->create_resource_view(target,resource_usage::render_target,resource_view_desc(f),&v)){++blocked;native_status="Present fallback RTV creation failed";}}
 if(v.handle){++present_fallbacks;apply_color(r,r->get_command_queue()->get_immediate_command_list(),v,resource_usage::present);}
 }}
 }
 ++frame;if(legion_log&&frame%300==0){fprintf(legion_log,"FRAME %u enabled=%u callbacks=%u present_fallbacks=%u applied=%u blocked=%u status=%s\n",frame,unsigned(enabled),callbacks,present_fallbacks,applied,blocked,native_status);fflush(legion_log);}
}
static void overlay(effect_runtime*){std::lock_guard<std::mutex>l(mx);ImGui::TextUnformatted("FC27 Enhanced v0.2 | Lightweight color test");
 ImGui::Checkbox("Enable display-color test (HUD may be affected)",&enabled);
 ImGui::TextWrapped("%s",native_status);ImGui::Text("Effect callbacks %u | fallback %u | applied %u | blocked %u",callbacks,present_fallbacks,applied,blocked);
 ImGui::TextDisabled("No game draw/descriptor tracking. VMB and DLAA inactive.");
 if(ImGui::Button("Reset color"))settings=GraphicsSettings{};
 ImGui::SliderFloat("Soft bloom",&settings.bloom,0,2);ImGui::SliderFloat("Bloom threshold",&settings.threshold,0,1);ImGui::SliderFloat("Bloom radius",&settings.radius,1,20);
 ImGui::SliderFloat("Chromatic aberration",&settings.ca,0,3);ImGui::SliderFloat("Vignette",&settings.vignette,0,1);
 ImGui::SliderFloat("Exposure",&settings.exposure,-1,1);ImGui::SliderFloat("Display lighting",&settings.lighting,0,2);ImGui::SliderFloat("Contrast",&settings.contrast,.5,1.5);
 ImGui::SliderFloat("Saturation",&settings.saturation,0,2);ImGui::SliderFloat("Temperature",&settings.temperature,-1,1);
}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){
 if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;
 wchar_t p[MAX_PATH];DWORD n=GetModuleFileNameW(m,p,MAX_PATH);if(n&&n<MAX_PATH){std::wstring path(p,n);path.resize(path.find_last_of(L'.'));legion_log=_wfopen((path+L".log").c_str(),L"w");}
 if(legion_log){fprintf(legion_log,"FC27 Enhanced v0.2 lightweight display-color test; no game event tracking\n");fflush(legion_log);}
 using reshade::addon_event;reshade::register_event<addon_event::reshade_begin_effects>(begin_effects);
 reshade::register_event<addon_event::destroy_effect_runtime>(destroy_runtime);
 reshade::register_event<addon_event::reshade_present>(present);
 reshade::register_overlay("FC27 Enhanced",overlay);
 }else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("FC27 Enhanced",overlay);reshade::unregister_addon(m);if(legion_log)fclose(legion_log);}return TRUE;
}
