#include <windows.h>
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <d3dcompiler.h>
#include <cstring>
using namespace reshade::api;
extern "C" __declspec(dllexport) const char *NAME="FC27 Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Scene-only graphics experiment";
static std::mutex mx;
static FILE* legion_log=nullptr;
static std::atomic<bool> enabled{false};
static thread_local bool internal=false;
static unsigned frame=0,hits=0,applied=0,blocked=0,mb_hits=0,last_frame=~0u;
static unsigned shader_matches=0, scene_binds=0, scene_draws=0, indexed_draws=0, shape_rejects=0, rt_rejects=0, resource_rejects=0, size_rejects=0;
static constexpr uint64_t scene_hash=0x05e9b91a3a3efb7aull;
static constexpr uint64_t temporal_hash=0x599e8946c5916607ull;
static unsigned temporal_matches=0,temporal_dispatches=0,velocity_resolved=0,velocity_readable=0,rt_resolved=0;
static std::unordered_map<uint64_t,bool> temporal_pipelines;
static std::unordered_map<uint64_t,std::unordered_map<uint32_t,resource>> descriptor_velocity;
static command_queue* graphics_queue=nullptr;
static bool isdx(device*d){return d->get_api()==device_api::d3d12;}
struct Texture{resource_desc desc;resource_view srv={0};};
struct Table{shader_stage stage;pipeline_layout layout;uint32_t first;std::vector<descriptor_table> tables;std::vector<uint32_t> offsets;};
struct Push{shader_stage stage;pipeline_layout layout;uint32_t param;descriptor_table_update update;std::vector<buffer_range> buffers;};
struct Constants{shader_stage stage;pipeline_layout layout;uint32_t param,first;std::vector<uint32_t> data;};
struct VB{resource res;uint64_t offset;uint32_t stride;};
struct State{
 pipeline p={0};pipeline_stage stages=pipeline_stage::all_graphics;bool target=false,inside=false,unsupported=false;
 std::vector<resource_view> rt;resource_view ds={0};
 bool temporal=false;descriptor_table temporal_table={0};resource temporal_motion={0};unsigned temporal_frame=~0u;
 std::vector<viewport> vp;std::vector<rect> scissors;
 std::unordered_map<dynamic_state,uint32_t> dynamic;
 std::vector<Table> tables;std::vector<Push> pushes;std::vector<Constants> constants;
 pipeline_layout root_layout={0};
 std::unordered_map<uint32_t,VB> vb;resource ib={0};uint64_t iboff=0;uint32_t ibsize=0;
};
static std::unordered_map<command_list*,State> lists;
static std::unordered_map<uint64_t,bool> pipelines;
static std::unordered_map<uint64_t,pipeline_layout> scene_layouts;
static std::unordered_map<uint64_t,unsigned> layout_requirements;
static std::unordered_map<uint64_t,Texture> textures;
static std::unordered_map<uint64_t,resource> views;
static std::unordered_map<uint64_t,unsigned> motion_seen;
static std::unordered_map<command_list*,std::unordered_map<uint64_t,resource_usage>> pending;
struct Motion{resource_usage state;command_queue*q;unsigned frame;};
static std::unordered_map<uint64_t,Motion> submitted;
static uint64_t hash(const void*p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static void init_res(device*d,const resource_desc&r,const subresource_data*,resource_usage,resource h){if(internal||!isdx(d)||r.type!=resource_type::texture_2d||r.texture.width<640||r.texture.height<360)return;std::lock_guard<std::mutex>l(mx);textures[h.handle]={r,{0}};}
static void destroy_res(device*d,resource h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);textures.erase(h.handle);submitted.erase(h.handle);motion_seen.erase(h.handle);for(auto&heap:descriptor_velocity)for(auto i=heap.second.begin();i!=heap.second.end();)if(i->second.handle==h.handle)i=heap.second.erase(i);else ++i;}
static void init_view(device*d,resource r,resource_usage kind,const resource_view_desc&v,resource_view h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);views.erase(h.handle);auto i=textures.find(r.handle);if(i==textures.end())return;views[h.handle]=r;if((unsigned(kind)&unsigned(resource_usage::shader_resource))&&v.format==format::r16g16_float)i->second.srv=h;}
static void destroy_view(device*d,resource_view h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);auto v=views.find(h.handle);if(v!=views.end()){auto t=textures.find(v->second.handle);if(t!=textures.end()&&t->second.srv.handle==h.handle)t->second.srv={0};views.erase(v);}}
static void init_pipe(device*d,pipeline_layout lay,uint32_t n,const pipeline_subobject*s,pipeline p){if(internal||!isdx(d))return;bool target=false,temporal=false;for(unsigned i=0;i<n;i++)if((s[i].type==pipeline_subobject_type::pixel_shader||s[i].type==pipeline_subobject_type::compute_shader)&&s[i].data&&s[i].count){auto*a=static_cast<const shader_desc*>(s[i].data);for(unsigned j=0;j<s[i].count;j++)if(a[j].code&&a[j].code_size){auto h=hash(a[j].code,a[j].code_size);if(s[i].type==pipeline_subobject_type::pixel_shader&&h==scene_hash)target=true;if(s[i].type==pipeline_subobject_type::compute_shader&&h==temporal_hash)temporal=true;}}
 if(temporal){std::lock_guard<std::mutex>l(mx);temporal_pipelines[p.handle]=true;++temporal_matches;}
 if(target){std::lock_guard<std::mutex>l(mx);pipelines[p.handle]=true;scene_layouts[p.handle]=lay;++shader_matches;if(legion_log&&shader_matches<=8){fprintf(legion_log,"SCENE_SHADER pipeline=%llx\n",(unsigned long long)p.handle);fflush(legion_log);}}}
static void destroy_pipe(device*d,pipeline p){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);pipelines.erase(p.handle);scene_layouts.erase(p.handle);temporal_pipelines.erase(p.handle);}
static void reset(command_list*c){if(internal)return;std::lock_guard<std::mutex>l(mx);lists.erase(c);pending.erase(c);}
static void bind(command_list*c,pipeline_stage stage,pipeline p){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(unsigned(stage)&unsigned(pipeline_stage::compute_shader))lists[c].temporal=temporal_pipelines.count(p.handle)!=0;if(unsigned(stage)&unsigned(pipeline_stage::pixel_shader)){auto&s=lists[c];s.p=p;s.stages=stage;s.target=pipelines.count(p.handle)!=0;if(s.target)++scene_binds;}}
static void rt(command_list*c,uint32_t n,const resource_view*v,resource_view ds){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];s.rt.clear();if(n&&v)s.rt.assign(v,v+n);s.ds=ds;if(false&&n>=5&&v){auto a=views.find(v[4].handle);if(a!=views.end()){auto t=textures.find(a->second.handle);if(t!=textures.end()&&(t->second.desc.texture.format==format::r16g16_float||t->second.desc.texture.format==format::r16g16_typeless))motion_seen[a->second.handle]=frame;}}}
static bool begin(command_list*c,uint32_t,const render_pass_render_target_desc*,const render_pass_depth_stencil_desc*,render_pass_flags){if(!enabled.load(std::memory_order_relaxed))return false;if(!internal&&isdx(c->get_device())){std::lock_guard<std::mutex>l(mx);lists[c].inside=true;}return false;}
static bool end(command_list*c){if(!enabled.load(std::memory_order_relaxed))return false;if(!internal&&isdx(c->get_device())){std::lock_guard<std::mutex>l(mx);lists[c].inside=false;}return false;}
static void vp(command_list*c,uint32_t first,uint32_t n,const viewport*v){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(!v||first>=16||n>16-first)return;auto&a=lists[c].vp;if(a.size()<first+n)a.resize(first+n);for(unsigned i=0;i<n;i++)a[first+i]=v[i];}
static void sc(command_list*c,uint32_t first,uint32_t n,const rect*v){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(!v||first>=16||n>16-first)return;auto&a=lists[c].scissors;if(a.size()<first+n)a.resize(first+n);for(unsigned i=0;i<n;i++)a[first+i]=v[i];}
static void dyn(command_list*c,uint32_t n,const dynamic_state*k,const uint32_t*v){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(!k||!v)return;for(unsigned i=0;i<n;i++)lists[c].dynamic[k[i]]=v[i];}
static void layout_init(device*d,uint32_t n,const pipeline_layout_param*,pipeline_layout lay){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);layout_requirements[lay.handle]=n;}
static void layout_destroy(device*d,pipeline_layout lay){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);layout_requirements.erase(lay.handle);}
static void graphics_layout(State&s,pipeline_layout lay){if(s.root_layout.handle==lay.handle)return;s.root_layout=lay;s.tables.clear();s.pushes.clear();s.constants.clear();s.unsupported=false;}
static void tables(command_list*c,shader_stage st,pipeline_layout lay,uint32_t first,uint32_t n,const descriptor_table*t,uint32_t no,const uint32_t*o){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];if((unsigned(st)&unsigned(shader_stage::compute))&&t&&n<=64){if(first<=1&&1-first<n)s.temporal_table=t[1-first];}if(!(unsigned(st)&unsigned(shader_stage::all_graphics)))return;graphics_layout(s,lay);if(!t||n>64||no){s.unsupported=true;return;}for(unsigned i=0;i<n;i++){bool found=false;for(auto&a:s.tables)if(a.stage==st&&a.first==first+i){a.layout=lay;a.tables={t[i]};found=true;break;}if(!found)s.tables.push_back({st,lay,first+i,{t[i]}, {}});}}
static void push(command_list*c,shader_stage st,pipeline_layout lay,uint32_t param,const descriptor_table_update&u){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(!(unsigned(st)&unsigned(shader_stage::all_graphics)))return;auto&s=lists[c];graphics_layout(s,lay);if(u.type!=descriptor_type::constant_buffer||u.count!=1||!u.descriptors){s.unsupported=true;if(s.target&&legion_log&&blocked<8){fprintf(legion_log,"ROOT_UNSUPPORTED param=%u type=%u count=%u\n",param,unsigned(u.type),u.count);fflush(legion_log);}return;}Push p{st,lay,param,u,{*(const buffer_range*)u.descriptors}};p.update.descriptors=nullptr;for(auto&a:s.pushes)if(a.stage==st&&a.param==param&&a.update.binding==u.binding){a=std::move(p);return;}s.pushes.push_back(std::move(p));}
static void constants(command_list*c,shader_stage st,pipeline_layout lay,uint32_t param,uint32_t first,uint32_t n,const void*v){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(!(unsigned(st)&unsigned(shader_stage::all_graphics)))return;auto&s=lists[c];graphics_layout(s,lay);if(!v||n>64||s.constants.size()>128){s.unsupported=true;return;}auto*b=(const uint32_t*)v;for(auto&a:s.constants)if(a.stage==st&&a.param==param&&a.first==first&&a.data.size()==n){a.layout=lay;a.data.assign(b,b+n);return;}s.constants.push_back({st,lay,param,first,std::vector<uint32_t>(b,b+n)});}
static void vb(command_list*c,uint32_t first,uint32_t n,const resource*b,const uint64_t*o,const uint32_t*s){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(!b||n>32)return;for(unsigned i=0;i<n;i++)lists[c].vb[first+i]={b[i],o?o[i]:0,s?s[i]:0};}
static void ib(command_list*c,resource b,uint64_t o,uint32_t s){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&a=lists[c];a.ib=b;a.iboff=o;a.ibsize=s;}
// Track only candidate RG16 resources in CPU/GPU descriptor copies while enabled.
static bool location(device*d,descriptor_table t,uint32_t binding,descriptor_heap&heap,uint32_t&offset){if(!t.handle)return false;d->get_descriptor_heap_offset(t,binding,0,&heap,&offset);return heap.handle!=0;}
static bool update_velocity(device*d,uint32_t n,const descriptor_table_update*u){
 if(internal||!enabled.load(std::memory_order_relaxed)||!isdx(d)||!u)return false;
 std::lock_guard<std::mutex>l(mx);
 for(unsigned j=0;j<n;j++){const auto&a=u[j];descriptor_heap heap={0};uint32_t off=0;if(!location(d,a.table,a.binding,heap,off))continue;
 if(a.count>4096){descriptor_velocity.erase(heap.handle);continue;}
 auto hi=descriptor_velocity.find(heap.handle);
 for(unsigned i=0;i<a.count;i++){if(hi!=descriptor_velocity.end())hi->second.erase(off+i);if(a.type!=descriptor_type::shader_resource_view||!a.descriptors)continue;
 auto v=static_cast<const resource_view*>(a.descriptors)[i];auto vi=views.find(v.handle);if(vi==views.end())continue;
 auto ti=textures.find(vi->second.handle);if(ti==textures.end()||!ti->second.srv.handle)continue;auto&desc=ti->second.desc.texture;
 if(desc.width!=1920||desc.height!=1080||desc.samples!=1||desc.levels!=1||desc.depth_or_layers!=1)continue;
 descriptor_velocity[heap.handle][off+i]=vi->second;hi=descriptor_velocity.find(heap.handle);if(hi->second.size()>8192){hi->second.clear();break;}}
 }if(descriptor_velocity.size()>128)descriptor_velocity.clear();return false;
}
static bool copy_velocity(device*d,uint32_t n,const descriptor_table_copy*a){
 if(internal||!enabled.load(std::memory_order_relaxed)||!isdx(d)||!a)return false;
 std::lock_guard<std::mutex>l(mx);
 for(unsigned j=0;j<n;j++){auto&v=a[j];descriptor_heap sh={0},dh={0};uint32_t so=0,doo=0;
 if(!location(d,v.dest_table,v.dest_binding,dh,doo))continue;
 if(v.count>4096){descriptor_velocity.erase(dh.handle);continue;}
 std::vector<std::pair<uint32_t,resource>> copied;
 if(location(d,v.source_table,v.source_binding,sh,so)){auto src=descriptor_velocity.find(sh.handle);if(src!=descriptor_velocity.end())for(unsigned i=0;i<v.count;i++){auto e=src->second.find(so+i);if(e!=src->second.end())copied.push_back({i,e->second});}}
 auto dest=descriptor_velocity.find(dh.handle);if(dest!=descriptor_velocity.end())for(unsigned i=0;i<v.count;i++)dest->second.erase(doo+i);
 for(auto&e:copied)descriptor_velocity[dh.handle][doo+e.first]=e.second;auto check=descriptor_velocity.find(dh.handle);if(check!=descriptor_velocity.end()&&check->second.size()>8192)check->second.clear();
 }if(descriptor_velocity.size()>128)descriptor_velocity.clear();return false;
}
static bool dispatch_velocity(command_list*c,uint32_t,uint32_t,uint32_t){
 if(internal||!enabled.load(std::memory_order_relaxed)||!isdx(c->get_device()))return false;
 std::lock_guard<std::mutex>l(mx);auto li=lists.find(c);if(li==lists.end()||!li->second.temporal)return false;
 auto&s=li->second;++temporal_dispatches;s.temporal_motion={0};s.temporal_frame=~0u;descriptor_heap heap={0};uint32_t off=0;
 if(!location(c->get_device(),s.temporal_table,1,heap,off))return false;
 auto hi=descriptor_velocity.find(heap.handle);if(hi==descriptor_velocity.end())return false;auto ei=hi->second.find(off);if(ei==hi->second.end())return false;
 auto t=textures.find(ei->second.handle);if(t==textures.end()||!t->second.srv.handle)return false;
 s.temporal_motion=ei->second;s.temporal_frame=frame;++velocity_resolved;return false;
}
static void barriers(command_list*c,uint32_t n,const resource*r,const resource_usage*,const resource_usage*next){if(!enabled.load(std::memory_order_relaxed))return;if(internal||!isdx(c->get_device())||!r||!next)return;std::lock_guard<std::mutex>l(mx);for(unsigned i=0;i<n;i++){auto t=textures.find(r[i].handle);if(t==textures.end())continue;auto f=t->second.desc.texture.format;if(f!=format::r16g16_float&&f!=format::r16g16_typeless)continue;pending[c][r[i].handle]=next[i];}}
static void execute(command_queue*q,command_list*c){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto i=pending.find(c);if(i!=pending.end())for(auto&p:i->second)submitted[p.first]={p.second,q,frame};}

struct GraphicsSettings{
 float enabled_mb=0,samples=8,shutter=.5f,scale=.1f;
 float flip=0,maxpx=24,rejection=.25f,debug=0;
 float bloom=0,threshold=.75f,radius=6,ca=0;
 float vignette=0,exposure=0,contrast=1,saturation=1;
 float temperature=0,velocity_ready=0,width=1920,height=1080;
 float hdr=0,pad0=1,pad1=0,pad2=0;
};
static GraphicsSettings settings;
static const char* shader_source=R"HLSL(
cbuffer Settings:register(b0){
 float mb,samples,shutter,scale;
 float flip,maxpx,rejection,debug;
 float bloom,threshold,radius,ca;
 float vignette,exposure,contrast,saturation;
 float temperature,velocity_ready,width,height;
 float hdr,pad0,pad1,pad2;
};
Texture2D<float4> Scene:register(t0);
Texture2D<float2> Velocity:register(t1);
float4 VS(uint id:SV_VertexID):SV_Position{
 return float4(id==2?3:-1,id==1?-3:1,0,1);
}
float3 color(float2 uv){int2 p=int2(saturate(uv)*float2(width,height));p=clamp(p,int2(0,0),int2(width-1,height-1));return Scene.Load(int3(p,0)).rgb;}
float2 motion(float2 uv){uint w,h;Velocity.GetDimensions(w,h);int2 p=clamp(int2(saturate(uv)*float2(w,h)),int2(0,0),int2(w-1,h-1));float2 v=Velocity.Load(int3(p,0));return float2(v.x,v.y*(flip>.5?-1:1));}
float2 displacement(float2 v,float2 px){float2 d=v*scale*shutter;return d*min(1,maxpx/max(length(d/px),.001));}
float3 spectral(float2 uv,float2 off){float3 c=color(uv);if(ca>0){c.r=color(uv+off).r;c.b=color(uv-off).b;}return c;}
float4 PS(float4 pos:SV_Position):SV_Target{
 float2 uv=pos.xy/float2(width,height),px=1/float2(width,height);
 float2 radial=uv-.5;
 // CA is applied inside each accepted motion sample, never added from the sharp scene afterwards.
 float2 off=radial*px*ca*2;
 float3 col=spectral(uv,off);
 if(velocity_ready>.5&&(mb>.5||debug>.5)){
 float2 v=motion(uv);if(debug>.5)return float4(saturate(float3(.5+v*4,length(v)*8)),1);
 float2 delta=displacement(v,px);
 float len=length(delta/px);
 if(len>.35){
 int n=samples>12?16:8;float3 sum=0;float weight=0;
 [loop]for(int i=0;i<n;i++){
 float2 p=saturate(uv+delta*((i+.5)/n-.5));
 float2 sd=displacement(motion(p),px);
 float mismatch=length((sd-delta)/px);
 // Compare actual capped screen-space motion, not raw engine-specific vector magnitude.
 // Smooth bounded rejection avoids the hard stationary silhouette ring.
 float tolerance=max(2.0,len*.30);
 float gate=1-smoothstep(tolerance,tolerance*3+1,mismatch);
 float w=lerp(1,gate,saturate(rejection));
 sum+=spectral(p,off)*w;weight+=w;
 }
 if(weight>.0001)col=sum/weight;
 }
 }
 if(bloom>0){
 // Soft knee on luminance/peak brightness; keep chroma and include bright source pixels.
 float3 glow=0;float cutoff=threshold*.65;float knee=max(.08,cutoff*.5);
 [unroll]for(int j=0;j<8;j++){
 float a=6.2831853*j/8;
 float2 o=float2(cos(a),sin(a))*px*radius;
 float3 c=max(color(uv+o),0);
 float peak=max(c.r,max(c.g,c.b));
 float soft=saturate((peak-cutoff+knee)/(2*knee));
 float contribution=max(peak-cutoff,soft*soft*knee)/max(peak,.001);
 glow+=c*saturate(contribution);
 }
 col+=glow*(bloom*.25);
 }
 col*=exp2(exposure)*pad0;col=(col-.5)*contrast+.5;float lum=dot(col,float3(.2126,.7152,.0722));col=lerp(lum.xxx,col,saturation);col*=float3(1+temperature*.12,1,1-temperature*.12);col*=1-vignette*smoothstep(.25,.7,length(radial));return float4(hdr>.5?max(col,0):saturate(col),Scene.Load(int3(int2(pos.xy),0)).a);
}
)HLSL";
struct Native{device*d=nullptr;pipeline_layout layout={0};pipeline pipe={0};resource copy={0};resource_view srv={0};format fmt=format::unknown;bool failed=false;};
static std::unordered_map<uint64_t,Native> native_targets;
static const char* native_status="Waiting for scene";
static bool create_native(Native&x,device*d,format fmt,const resource_desc&desc){
 x.d=d;x.fmt=fmt;
 constant_range cr{};cr.count=24;cr.visibility=shader_stage::pixel;
 descriptor_range dr{};dr.count=2;dr.type=descriptor_type::shader_resource_view;dr.visibility=shader_stage::pixel;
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

static void restore(command_list*c,const State&s){
 c->bind_pipeline(s.stages,s.p);
 c->bind_render_targets_and_depth_stencil((uint32_t)s.rt.size(),s.rt.data(),s.ds);
 if(!s.vp.empty())c->bind_viewports(0,(uint32_t)s.vp.size(),s.vp.data());
 if(!s.scissors.empty())c->bind_scissor_rects(0,(uint32_t)s.scissors.size(),s.scissors.data());
 for(auto&p:s.dynamic)c->bind_pipeline_state(p.first,p.second);
 for(auto&p:s.vb)c->bind_vertex_buffers(p.first,1,&p.second.res,&p.second.offset,&p.second.stride);
 if(s.ib.handle)c->bind_index_buffer(s.ib,s.iboff,s.ibsize);
 for(auto&t:s.tables)c->bind_descriptor_tables(t.stage,t.layout,t.first,(uint32_t)t.tables.size(),t.tables.data());
 for(auto&p:s.pushes){auto u=p.update;u.descriptors=p.buffers.data();c->push_descriptors(p.stage,p.layout,p.param,u);}
 for(auto&p:s.constants)c->push_constants(p.stage,p.layout,p.param,p.first,(uint32_t)p.data.size(),p.data.data());
}

static bool scene_draw(command_list*c,uint32_t n,uint32_t inst,uint32_t first,uint32_t fi,bool indexed,int32_t base_vertex){
 if(internal||!enabled.load(std::memory_order_relaxed)||!isdx(c->get_device()))return false;
 State saved;resource_view motion={0};resource target={0};resource_desc desc;GraphicsSettings cfg;format fmt=format::unknown;
 {std::lock_guard<std::mutex>l(mx);auto i=lists.find(c);if(i==lists.end())return false;auto&s=i->second;
 if(!s.target)return false;++scene_draws;if(indexed)++indexed_draws;
 if(scene_draws<=12&&legion_log){fprintf(legion_log,"SCENE_DRAW indexed=%u count=%u instances=%u rt=%zu ds=%llx inside=%u unsupported=%u vp=%zu sc=%zu tables=%zu\n",unsigned(indexed),n,inst,s.rt.size(),(unsigned long long)s.ds.handle,unsigned(s.inside),unsigned(s.unsupported),s.vp.size(),s.scissors.size(),s.tables.size());fflush(legion_log);}
 if(inst!=1||(indexed?n!=6:(n!=3&&n!=4&&n!=6))){++shape_rejects;native_status="Scene matched: unsupported draw shape";return false;}
 if(s.rt.size()!=1||s.ds.handle){++rt_rejects;native_status="Scene matched: render target/depth guard";return false;}auto*dev=c->get_device();
 // D3D12 swapchain RTVs may not appear in init_resource_view metadata.
 // Resolve the currently bound descriptor directly, as validated by probe v0.5.
 target=dev->get_resource_from_view(s.rt[0]);
 if(!target.handle){++resource_rejects;native_status="Scene matched: RTV resolution failed";return false;}
 ++rt_resolved;auto d=dev->get_resource_desc(target);
 if(d.type!=resource_type::texture_2d){++resource_rejects;native_status="Scene matched: not a 2D texture";return false;}
 if(d.texture.width!=1920||d.texture.height!=1080||d.texture.samples!=1||d.texture.levels!=1||d.texture.depth_or_layers!=1){++size_rejects;native_status="Scene matched: size/sample guard";if(size_rejects<=8&&legion_log){fprintf(legion_log,"SCENE_SIZE %u x %u samples=%u levels=%u layers=%u\n",d.texture.width,d.texture.height,d.texture.samples,d.texture.levels,d.texture.depth_or_layers);fflush(legion_log);}return false;}++hits;
 if(indexed&&!s.ib.handle){++blocked;native_status="Blocked: missing original index buffer";return false;}
 if(s.inside||last_frame==frame||s.vp.empty()||s.scissors.empty()||s.tables.empty()){++blocked;native_status="Blocked: render pass or incomplete state";return false;}
 auto sl=scene_layouts.find(s.p.handle);if(sl==scene_layouts.end()||!sl->second.handle||s.root_layout.handle!=sl->second.handle){++blocked;native_status="Blocked: scene root layout not observed";return false;}
 if(s.unsupported){++blocked;native_status="Blocked: unsupported scene root parameter";return false;}
 // All root slots must have observed bindings; do not restore stale data from other layouts.
 auto req=layout_requirements.find(s.root_layout.handle);
 if(req==layout_requirements.end()||req->second>64){++blocked;native_status="Blocked: unknown scene root layout";return false;}
 uint64_t slots=0;for(auto&t:s.tables)if(t.first<64)slots|=1ull<<t.first;for(auto&p:s.pushes)if(p.param<64)slots|=1ull<<p.param;for(auto&k:s.constants)if(k.param<64)slots|=1ull<<k.param;
 uint64_t expected=req->second==64?~0ull:((1ull<<req->second)-1ull);
 if((slots&expected)!=expected){++blocked;native_status="Blocked: incomplete scene root bindings";if(blocked<=12&&legion_log){fprintf(legion_log,"ROOT_COVERAGE expected=%llx observed=%llx count=%u\n",(unsigned long long)expected,(unsigned long long)slots,req->second);fflush(legion_log);}return false;}
 cfg=settings;desc=d;auto rawfmt=c->get_device()->get_resource_view_desc(s.rt[0]).format;
 fmt=rawfmt==format::unknown?format_to_default_typed(d.texture.format):rawfmt;
 static unsigned last_raw=~0u,last_res=~0u;
 if(last_raw!=unsigned(rawfmt)||last_res!=unsigned(d.texture.format)){last_raw=unsigned(rawfmt);last_res=unsigned(d.texture.format);if(legion_log){fprintf(legion_log,"SCENE_FORMAT view=%u resource=%u resolved=%u usage=%x\n",last_raw,last_res,unsigned(fmt),unsigned(d.usage));fflush(legion_log);}}
 if(fmt!=format::b8g8r8a8_unorm&&fmt!=format::r8g8b8a8_unorm&&fmt!=format::r10g10b10a2_unorm&&fmt!=format::r16g16b16a16_float&&fmt!=format::r11g11b10_float&&fmt!=format::r8g8b8a8_unorm_srgb&&fmt!=format::b8g8r8a8_unorm_srgb&&fmt!=format::b8g8r8x8_unorm&&fmt!=format::b8g8r8x8_unorm_srgb&&fmt!=format::r16g16b16a16_unorm&&fmt!=format::r32g32b32a32_float){++blocked;native_status="Blocked: unsupported color format (see SCENE_FORMAT in log)";return false;}
 if(format_to_typeless(fmt)!=format_to_typeless(d.texture.format)){++blocked;native_status="Blocked: incompatible view/resource formats";return false;}
 if((cfg.enabled_mb>.5f||cfg.debug>.5f)&&s.temporal_motion.handle&&s.temporal_frame==frame){
 auto t=textures.find(s.temporal_motion.handle);auto pi=pending.find(c);
 if(t!=textures.end()&&t->second.srv.handle&&pi!=pending.end()&&s.temporal_motion.handle!=target.handle){
 auto st=pi->second.find(s.temporal_motion.handle);
 if(st!=pi->second.end()&&st->second==resource_usage::shader_resource){motion=t->second.srv;++velocity_readable;}
 }
 }
 saved=s;last_frame=frame;
 }
 internal=true;
 // Serialize native cache access separately from event tracking; callbacks ignore internal work.
 static std::mutex native_mutex;std::lock_guard<std::mutex>nl(native_mutex);
 if(!native_targets.count(target.handle)&&native_targets.size()>=8){internal=false;std::lock_guard<std::mutex>l(mx);++blocked;native_status="Scene target cache limit; restart after resolution changes";return false;}auto&x=native_targets[target.handle];
 if(!x.pipe.handle&&!x.failed){if(!create_native(x,c->get_device(),fmt,desc)){release_native(x);x=Native{};x.failed=true;}}
 if(x.failed||!x.srv.handle||x.fmt!=fmt){internal=false;std::lock_guard<std::mutex>l(mx);++blocked;native_status="Native pipeline creation failed; original draw retained";return false;}
 if(indexed)c->draw_indexed(n,inst,first,base_vertex,fi);else c->draw(n,inst,first,fi);
 resource rr[]={target,x.copy};resource_usage before[]={resource_usage::render_target,resource_usage::shader_resource};resource_usage after[]={resource_usage::copy_source,resource_usage::copy_dest};
 c->barrier(2,rr,before,after);c->copy_resource(target,x.copy);c->barrier(2,rr,after,before);
 c->bind_pipeline(pipeline_stage::all_graphics,x.pipe);
 c->bind_render_targets_and_depth_stencil(1,saved.rt.data(),{0});
 viewport vp{};vp.width=1920;vp.height=1080;vp.max_depth=1;rect sc{0,0,1920,1080};c->bind_viewports(0,1,&vp);c->bind_scissor_rects(0,1,&sc);c->bind_pipeline_state(dynamic_state::primitive_topology,uint32_t(primitive_topology::triangle_list));
 cfg.hdr=(fmt==format::r11g11b10_float||fmt==format::r16g16b16a16_float||fmt==format::r32g32b32a32_float)?1.f:0.f;cfg.velocity_ready=motion.handle?1.f:0.f;resource_view srvs[]={x.srv,motion.handle?motion:x.srv};
 descriptor_table_update update{};update.count=2;update.type=descriptor_type::shader_resource_view;update.descriptors=srvs;
 c->push_descriptors(shader_stage::pixel,x.layout,1,update);c->push_constants(shader_stage::pixel,x.layout,0,0,24,&cfg);c->draw(3,1,0,0);
 restore(c,saved);internal=false;{std::lock_guard<std::mutex>l(mx);++applied;if(motion.handle)++mb_hits;native_status=motion.handle?"Scene graphics + velocity":"Scene graphics (velocity not available)";}return true;
}
static bool draw(command_list*c,uint32_t n,uint32_t inst,uint32_t first,uint32_t fi){return scene_draw(c,n,inst,first,fi,false,0);}
static bool indexed(command_list*c,uint32_t n,uint32_t inst,uint32_t first,int32_t base_vertex,uint32_t fi){return scene_draw(c,n,inst,first,fi,true,base_vertex);}
static void present(effect_runtime*r){if(!isdx(r->get_device()))return;std::lock_guard<std::mutex>l(mx);++frame;if(legion_log&&frame%120==0){fprintf(legion_log,"FRAME %u enabled=%u hits=%u applied=%u blocked=%u velocity=%u status=%s shader=%u binds=%u draws=%u indexed=%u shape_reject=%u rt_reject=%u resource_reject=%u size_reject=%u temporal=%u temporal_dispatch=%u resolved=%u readable=%u rtv_resolved=%u\n",frame,unsigned(enabled.load()),hits,applied,blocked,mb_hits,native_status,shader_matches,scene_binds,scene_draws,indexed_draws,shape_rejects,rt_rejects,resource_rejects,size_rejects,temporal_matches,temporal_dispatches,velocity_resolved,velocity_readable,rt_resolved);fflush(legion_log);}}
static void overlay(effect_runtime*){std::lock_guard<std::mutex>l(mx);ImGui::TextUnformatted("FC27 Enhanced v0.1.4 | Native Graphics");
 bool e=enabled.load();if(ImGui::Checkbox("Enable experimental graphics",&e)){lists.clear();pending.clear();descriptor_velocity.clear();enabled=e;}
 ImGui::TextWrapped("%s",native_status);ImGui::Text("Matched %u | applied %u | blocked %u | velocity %u",hits,applied,blocked,mb_hits);
 ImGui::Text("Shader %u | binds %u | draws %u (indexed %u)",shader_matches,scene_binds,scene_draws,indexed_draws);
 ImGui::Text("Rejected shape %u | RT %u | resource %u | size %u",shape_rejects,rt_rejects,resource_rejects,size_rejects);
 ImGui::Text("Temporal PSO %u | dispatch %u | resolved %u | readable %u",temporal_matches,temporal_dispatches,velocity_resolved,velocity_readable);
 if(ImGui::Button("Reset graphics"))settings=GraphicsSettings{};
 auto toggle=[](const char*name,float&v){bool b=v>.5;if(ImGui::Checkbox(name,&b))v=b?1.f:0.f;};
 toggle("Vector preview (experimental)",settings.debug);
 toggle("Vector motion blur",settings.enabled_mb);
 bool quality=settings.samples>12;if(ImGui::Checkbox("Quality 16 samples (off: 8)",&quality))settings.samples=quality?16.f:8.f;
 ImGui::SliderFloat("Shutter",&settings.shutter,0,1);
 ImGui::SliderFloat("Vector scale",&settings.scale,0,2);
 ImGui::SliderFloat("Velocity rejection",&settings.rejection,0,1);
 toggle("Flip Y",settings.flip);
 ImGui::TextDisabled("Targeted RG16F: compute param 1 / slot 1; same-list readable only");
 
 ImGui::Separator();ImGui::SliderFloat("Soft bloom",&settings.bloom,0,2);ImGui::SliderFloat("Bloom threshold",&settings.threshold,0,1);ImGui::SliderFloat("Bloom radius",&settings.radius,1,20);ImGui::SliderFloat("Chromatic aberration",&settings.ca,0,3);ImGui::SliderFloat("Vignette",&settings.vignette,0,1);
 ImGui::SliderFloat("Exposure",&settings.exposure,-1,1);ImGui::SliderFloat("Lighting intensity",&settings.pad0,0,2);ImGui::SliderFloat("Contrast",&settings.contrast,.5,1.5);ImGui::SliderFloat("Saturation",&settings.saturation,0,2);ImGui::SliderFloat("Temperature",&settings.temperature,-1,1);
 ImGui::TextDisabled("No external FX; no capture hooks; 1080p scene-only experiment.");
}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;wchar_t p[MAX_PATH];DWORD n=GetModuleFileNameW(m,p,MAX_PATH);if(n&&n<MAX_PATH){std::wstring path(p,n);path.resize(path.find_last_of(L'.'));legion_log=_wfopen((path+L".log").c_str(),L"w");}if(legion_log){fprintf(legion_log,"FC27 Enhanced v0.1.4 native graphics; capture removed\n");fflush(legion_log);}
using reshade::addon_event;
#define REG(e,f) reshade::register_event<addon_event::e>(f)
REG(init_resource,init_res);REG(destroy_resource,destroy_res);REG(init_resource_view,init_view);REG(destroy_resource_view,destroy_view);REG(init_pipeline,init_pipe);REG(destroy_pipeline,destroy_pipe);REG(init_pipeline_layout,layout_init);REG(destroy_pipeline_layout,layout_destroy);REG(reset_command_list,reset);REG(destroy_command_list,reset);REG(bind_pipeline,bind);REG(bind_render_targets_and_depth_stencil,rt);REG(begin_render_pass,begin);REG(end_render_pass,end);REG(bind_viewports,vp);REG(bind_scissor_rects,sc);REG(bind_pipeline_states,dyn);REG(bind_descriptor_tables,tables);REG(push_descriptors,push);REG(push_constants,constants);REG(bind_vertex_buffers,vb);REG(bind_index_buffer,ib);REG(barrier,barriers);REG(update_descriptor_tables,update_velocity);REG(copy_descriptor_tables,copy_velocity);REG(dispatch,dispatch_velocity);REG(draw,draw);REG(draw_indexed,indexed);REG(reshade_present,present);
#undef REG
reshade::register_overlay("FC27 Enhanced",overlay);
}else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("FC27 Enhanced",overlay);reshade::unregister_addon(m);if(legion_log)fclose(legion_log);}return TRUE;}
