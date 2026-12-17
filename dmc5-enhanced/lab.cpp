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
extern "C" __declspec(dllexport) const char *NAME="DMC5 Motivated Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Scene-only graphics experiment";
static std::mutex mx;
static FILE* dmc_log=nullptr;
static std::atomic<bool> enabled{false};
static thread_local bool internal=false;
static unsigned frame=0,hits=0,applied=0,blocked=0,mb_hits=0,last_frame=~0u;
static unsigned scene_pipelines=0,scene_binds=0,scene_draws=0,indexed_draws=0,velocity_dispatches=0; static unsigned last_reason_frame=~0u;
static constexpr uint64_t scene_hash=0x39cffecfa61a708bull;
static constexpr uint64_t velocity_hash=0x914de454769b0352ull, depth_pass_hash=0x3fe651e37dc0282eull;
static command_queue* graphics_queue=nullptr;
static bool isdx(device*d){return d&&d->get_api()==device_api::d3d12;}
static std::atomic<unsigned long long> raw_presents{0},effect_presents{0},all_pipelines{0},all_draws{0},all_dispatches{0};
static std::atomic<unsigned> api_seen{0};
static const char* api_name(unsigned a){return a==unsigned(device_api::d3d12)?"DX12":a==unsigned(device_api::d3d11)?"DX11":a==0?"not observed":"other";}
static void init_device(device*d){if(!d)return;api_seen=unsigned(d->get_api());if(dmc_log){fprintf(dmc_log,"DEVICE api=%x (%s)\n",api_seen.load(),api_name(api_seen.load()));fflush(dmc_log);}}
struct Texture{resource_desc desc;resource_view srv={0};};
struct Table{shader_stage stage;pipeline_layout layout;uint32_t first;std::vector<descriptor_table> tables;std::vector<uint32_t> offsets;};
struct Push{shader_stage stage;pipeline_layout layout;uint32_t param;descriptor_table_update update;std::vector<buffer_range> buffers;};
struct Constants{shader_stage stage;pipeline_layout layout;uint32_t param,first;std::vector<uint32_t> data;};
struct VB{resource res;uint64_t offset;uint32_t stride;};
struct State{
 pipeline p={0};pipeline_stage stages=pipeline_stage::all_graphics;bool target=false,inside=false,unsupported=false,velocity_pass=false,depth_pass=false;
 std::vector<resource_view> rt;resource_view ds={0};
 std::vector<viewport> vp;std::vector<rect> scissors;
 std::unordered_map<dynamic_state,uint32_t> dynamic;
 std::vector<Table> tables;std::vector<Push> pushes;std::vector<Constants> constants;
 std::unordered_map<uint32_t,VB> vb;resource ib={0};uint64_t iboff=0;uint32_t ibsize=0;
};
static std::unordered_map<command_list*,State> lists;
static std::unordered_map<uint64_t,unsigned> pipelines;
static std::unordered_map<uint64_t,Texture> textures;
static std::unordered_map<uint64_t,resource> views;
static std::unordered_map<uint64_t,unsigned> motion_seen,depth_seen;
struct Descriptor {resource res={0};unsigned type=0;};
static std::unordered_map<uint64_t,std::unordered_map<uint32_t,Descriptor>> descriptor_heaps;
static std::unordered_map<command_list*,std::unordered_map<uint64_t,resource_usage>> pending;
struct Motion{resource_usage state;command_queue*q;unsigned frame;};
static std::unordered_map<uint64_t,Motion> submitted;
static uint64_t hash(const void*p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static void init_res(device*d,const resource_desc&r,const subresource_data*,resource_usage,resource h){if(internal||!isdx(d)||r.type!=resource_type::texture_2d||r.texture.width<640||r.texture.height<360)return;std::lock_guard<std::mutex>l(mx);textures[h.handle]={r,{0}};}
static void destroy_res(device*d,resource h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);textures.erase(h.handle);submitted.erase(h.handle);motion_seen.erase(h.handle);depth_seen.erase(h.handle);}
static void init_view(device*d,resource r,resource_usage kind,const resource_view_desc&v,resource_view h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);auto i=textures.find(r.handle);if(i==textures.end())return;views[h.handle]=r;if((unsigned(kind)&unsigned(resource_usage::shader_resource))&&(v.format==format::r16g16_float||v.format==format::r32_float))i->second.srv=h;}
static void destroy_view(device*d,resource_view h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);auto v=views.find(h.handle);if(v!=views.end()){auto t=textures.find(v->second.handle);if(t!=textures.end()&&t->second.srv.handle==h.handle)t->second.srv={0};views.erase(v);}}
static void init_pipe(device*d,pipeline_layout,uint32_t n,const pipeline_subobject*s,pipeline p){
 if(internal)return;++all_pipelines;if(!isdx(d))return;unsigned kind=0;
 for(unsigned i=0;i<n;i++){if(!s[i].data||!s[i].count)continue;
 if(s[i].type!=pipeline_subobject_type::pixel_shader&&s[i].type!=pipeline_subobject_type::compute_shader)continue;
 for(unsigned j=0;j<s[i].count;j++){auto&a=((const shader_desc*)s[i].data)[j];if(!a.code||!a.code_size)continue;auto h=hash(a.code,a.code_size);
 if(h==scene_hash)kind=1;else if(h==velocity_hash)kind=2;else if(h==depth_pass_hash)kind=3;}}
 if(kind){std::lock_guard<std::mutex>l(mx);pipelines[p.handle]=kind;if(kind==1)++scene_pipelines;if(dmc_log){fprintf(dmc_log,"MATCH pipeline=%llx kind=%u\n",(unsigned long long)p.handle,kind);fflush(dmc_log);}}
}
static void destroy_pipe(device*d,pipeline p){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);pipelines.erase(p.handle);}
static void reset(command_list*c){if(internal)return;std::lock_guard<std::mutex>l(mx);lists.erase(c);pending.erase(c);}
static void bind(command_list*c,pipeline_stage stage,pipeline p){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];auto i=pipelines.find(p.handle);unsigned k=i==pipelines.end()?0:i->second;
 if(unsigned(stage)&unsigned(pipeline_stage::pixel_shader)){s.p=p;s.stages=stage;s.target=k==1;s.depth_pass=k==3;if(s.target)++scene_binds;}
 if(unsigned(stage)&unsigned(pipeline_stage::compute_shader))s.velocity_pass=k==2;}
static void rt(command_list*c,uint32_t n,const resource_view*v,resource_view ds){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];s.rt.clear();if(n&&v)s.rt.assign(v,v+n);s.ds=ds;}
static bool begin(command_list*c,uint32_t,const render_pass_render_target_desc*,const render_pass_depth_stencil_desc*,render_pass_flags){if(!internal&&isdx(c->get_device())){std::lock_guard<std::mutex>l(mx);lists[c].inside=true;}return false;}
static bool end(command_list*c){if(!internal&&isdx(c->get_device())){std::lock_guard<std::mutex>l(mx);lists[c].inside=false;}return false;}
static void vp(command_list*c,uint32_t first,uint32_t n,const viewport*v){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&a=lists[c].vp;if(a.size()<first+n)a.resize(first+n);for(unsigned i=0;i<n;i++)a[first+i]=v[i];}
static void sc(command_list*c,uint32_t first,uint32_t n,const rect*v){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&a=lists[c].scissors;if(a.size()<first+n)a.resize(first+n);for(unsigned i=0;i<n;i++)a[first+i]=v[i];}
static void dyn(command_list*c,uint32_t n,const dynamic_state*k,const uint32_t*v){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);for(unsigned i=0;i<n;i++)lists[c].dynamic[k[i]]=v[i];}
static void tables(command_list*c,shader_stage st,pipeline_layout lay,uint32_t first,uint32_t n,const descriptor_table*t,uint32_t no,const uint32_t*o){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];if(no){s.unsupported=true;return;}for(unsigned i=0;i<n;i++){bool found=false;for(auto&a:s.tables)if(a.stage==st&&a.first==first+i){a.layout=lay;a.tables={t[i]};found=true;break;}if(!found)s.tables.push_back({st,lay,first+i,{t[i]}, {}});}}
static void push(command_list*c,shader_stage st,pipeline_layout lay,uint32_t param,const descriptor_table_update&u){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];if(u.type!=descriptor_type::constant_buffer||u.count!=1||!u.descriptors){s.unsupported=true;return;}Push p{st,lay,param,u,{*(const buffer_range*)u.descriptors}};p.update.descriptors=nullptr;for(auto&a:s.pushes)if(a.stage==st&&a.param==param&&a.update.binding==u.binding){a=std::move(p);return;}s.pushes.push_back(std::move(p));}
static void constants(command_list*c,shader_stage st,pipeline_layout lay,uint32_t param,uint32_t first,uint32_t n,const void*v){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];if(!v||n>64||s.constants.size()>128){s.unsupported=true;return;}auto*b=(const uint32_t*)v;for(auto&a:s.constants)if(a.stage==st&&a.param==param&&a.first==first&&a.data.size()==n){a.layout=lay;a.data.assign(b,b+n);return;}s.constants.push_back({st,lay,param,first,std::vector<uint32_t>(b,b+n)});}
static void vb(command_list*c,uint32_t first,uint32_t n,const resource*b,const uint64_t*o,const uint32_t*s){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);for(unsigned i=0;i<n;i++)lists[c].vb[first+i]={b[i],o?o[i]:0,s?s[i]:0};}
static void ib(command_list*c,resource b,uint64_t o,uint32_t s){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&a=lists[c];a.ib=b;a.iboff=o;a.ibsize=s;}
static bool heap_location(device*d,descriptor_table t,unsigned binding,descriptor_heap&h,uint32_t&o){if(!t.handle)return false;d->get_descriptor_heap_offset(t,binding,0,&h,&o);return h.handle!=0;}
static bool update_descriptors(device*d,uint32_t n,const descriptor_table_update*u){
 if(internal||!isdx(d))return false;std::lock_guard<std::mutex>l(mx);
 for(unsigned j=0;j<n;j++){auto&a=u[j];descriptor_heap h={0};uint32_t o=0;if(!a.descriptors||!heap_location(d,a.table,a.binding,h,o))continue;auto&m=descriptor_heaps[h.handle];bool tex=a.type==descriptor_type::shader_resource_view||a.type==descriptor_type::unordered_access_view;
 for(unsigned i=0;i<a.count;i++){m.erase(o+i);if(!tex)continue;auto v=((const resource_view*)a.descriptors)[i];auto it=views.find(v.handle);if(it!=views.end())m[o+i]={it->second,unsigned(a.type)};}}
 return false;}
static bool copy_descriptors(device*d,uint32_t n,const descriptor_table_copy*a){
 if(internal||!isdx(d))return false;std::lock_guard<std::mutex>l(mx);
 for(unsigned j=0;j<n;j++){auto&v=a[j];descriptor_heap sh={0},dh={0};uint32_t so=0,doo=0;if(!heap_location(d,v.source_table,v.source_binding,sh,so)||!heap_location(d,v.dest_table,v.dest_binding,dh,doo))continue;
 std::vector<Descriptor> tmp;tmp.reserve(v.count);auto&src=descriptor_heaps[sh.handle];for(unsigned i=0;i<v.count;i++){auto it=src.find(so+i);tmp.push_back(it==src.end()?Descriptor{}:it->second);}
 auto&dst=descriptor_heaps[dh.handle];for(unsigned i=0;i<v.count;i++){dst.erase(doo+i);if(tmp[i].res.handle)dst[doo+i]=tmp[i];}}
 return false;}
static resource bound_resource(command_list*c,const State&s,bool compute,unsigned param,unsigned slot,descriptor_type type){
 resource result={0};for(auto&t:s.tables){if(t.first!=param||t.tables.empty()||!(unsigned(t.stage)&unsigned(compute?shader_stage::compute:shader_stage::pixel)))continue;
 descriptor_heap h={0};uint32_t o=0;if(!heap_location(c->get_device(),t.tables[0],slot,h,o))continue;auto hi=descriptor_heaps.find(h.handle);if(hi==descriptor_heaps.end())continue;auto it=hi->second.find(o);if(it==hi->second.end()||it->second.type!=unsigned(type))continue;
 if(result.handle&&result.handle!=it->second.res.handle)return {0};result=it->second.res;}
 return result;}
static bool dispatch(command_list*c,uint32_t,uint32_t,uint32_t){
 if(internal)return false;++all_dispatches;if(!enabled.load()||!isdx(c->get_device()))return false;std::lock_guard<std::mutex>l(mx);auto i=lists.find(c);if(i==lists.end()||!i->second.velocity_pass)return false;
 ++velocity_dispatches;auto res=bound_resource(c,i->second,true,2,0,descriptor_type::unordered_access_view);auto t=textures.find(res.handle);
 if(t!=textures.end()&&(t->second.desc.texture.format==format::r16g16_float||t->second.desc.texture.format==format::r16g16_typeless)){motion_seen[res.handle]=frame;}
 return false;}
static void barriers(command_list*c,uint32_t n,const resource*r,const resource_usage*,const resource_usage*next){if(internal||!isdx(c->get_device())||!next)return;std::lock_guard<std::mutex>l(mx);for(unsigned i=0;i<n;i++){auto t=textures.find(r[i].handle);if(t==textures.end())continue;auto f=t->second.desc.texture.format;if(f!=format::r16g16_float&&f!=format::r16g16_typeless&&f!=format::r32_float&&f!=format::r32_typeless&&f!=format::d32_float)continue;pending[c][r[i].handle]=next[i];}}
static void execute(command_queue*q,command_list*c){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto i=pending.find(c);if(i!=pending.end())for(auto&p:i->second)submitted[p.first]={p.second,q,frame};}

struct GraphicsSettings{
 float enabled_mb=0,samples=16,shutter=.5f,scale=1.f;
 float flip=0,maxpx=24,rejection=.25f,debug=0;
 float bloom=0,threshold=.75f,radius=6,ca=0;
 float vignette=0,exposure=0,contrast=1,saturation=1;
 float temperature=0,velocity_ready=0,width=1920,height=1080;
 float hdr=0,ao=0,ao_radius=6,depth_ready=0;
 float reverse_depth=1,ao_bias=.002f,vector_uv=0,pad=0;
};
static GraphicsSettings settings;
static const char* shader_source=R"HLSL(
cbuffer Settings:register(b0){
 float mb,samples,shutter,scale;
 float flip,maxpx,rejection,debug;
 float bloom,threshold,radius,ca;
 float vignette,exposure,contrast,saturation;
 float temperature,velocity_ready,width,height;
 float hdr,ao,ao_radius,depth_ready;
 float reverse_depth,ao_bias,vector_uv,pad;
};
Texture2D<float4> Scene:register(t0);
Texture2D<float2> Velocity:register(t1);
Texture2D<float> Depth:register(t2);
float4 VS(uint id:SV_VertexID):SV_Position{
 return float4(id==2?3:-1,id==1?-3:1,0,1);
}
float3 color(float2 uv){int2 p=int2(saturate(uv)*float2(width,height));p=clamp(p,int2(0,0),int2(width-1,height-1));return Scene.Load(int3(p,0)).rgb;}
float2 motion(float2 uv){uint w,h;Velocity.GetDimensions(w,h);int2 p=clamp(int2(saturate(uv)*float2(w,h)),int2(0,0),int2(w-1,h-1));float2 v=Velocity.Load(int3(p,0));if(!all(isfinite(v)))return 0;v=float2(v.x,v.y*(flip>.5?-1:1));return vector_uv>.5?v:v/float2(w,h);}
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
 int n=samples>20?24:16;float3 sum=col;float weight=1;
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
 col=sum/weight;
 }
 }
 if(depth_ready>.5&&ao>0){
 // First-pass screen-space contact AO, not projection-correct GTAO.
 uint dw,dh;Depth.GetDimensions(dw,dh);int2 p=clamp(int2(uv*float2(dw,dh)),int2(0,0),int2(dw-1,dh-1));
 float z=Depth.Load(int3(p,0));if(isfinite(z)&&z>0.00001&&z<0.99999){
 float occ=0;[unroll]for(int j=0;j<8;j++){float a=6.2831853*j/8;int2 q=clamp(p+int2(round(float2(cos(a),sin(a))*ao_radius)),int2(0,0),int2(dw-1,dh-1));float d=Depth.Load(int3(q,0));float dz=(d-z)*(reverse_depth>.5?1:-1);if(isfinite(d))occ+=smoothstep(ao_bias,ao_bias*4,dz)*(1-smoothstep(ao_bias*8,ao_bias*32,dz));}
 col*=1-saturate(occ*.125*ao);
 }}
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
 col*=exp2(exposure);col=(col-.5)*contrast+.5;float lum=dot(col,float3(.2126,.7152,.0722));col=lerp(lum.xxx,col,saturation);col*=float3(1+temperature*.12,1,1-temperature*.12);col*=1-vignette*smoothstep(.25,.7,length(radial));return float4(hdr>.5?max(col,0):saturate(col),Scene.Load(int3(int2(pos.xy),0)).a);
}
)HLSL";
struct Native{device*d=nullptr;pipeline_layout layout={0};pipeline pipe={0};resource copy={0};resource_view srv={0};format fmt=format::unknown;bool failed=false;};
static std::unordered_map<uint64_t,Native> native_targets;
static const char* native_status="Waiting for scene";
static bool create_native(Native&x,device*d,format fmt,const resource_desc&desc){
 x.d=d;x.fmt=fmt;
 constant_range cr{};cr.count=28;cr.visibility=shader_stage::pixel;
 descriptor_range dr{};dr.count=3;dr.type=descriptor_type::shader_resource_view;dr.visibility=shader_stage::pixel;
 pipeline_layout_param params[]={pipeline_layout_param(cr),pipeline_layout_param(dr)};
 if(!d->create_pipeline_layout(2,params,&x.layout))return false;
 ID3DBlob *vs=nullptr,*ps=nullptr,*err=nullptr;
 auto compile=[&](const char*entry,const char*profile,ID3DBlob**out){HRESULT hr=D3DCompile(shader_source,strlen(shader_source),nullptr,nullptr,nullptr,entry,profile,D3DCOMPILE_OPTIMIZATION_LEVEL3,0,out,&err);if(err){if(dmc_log)fprintf(dmc_log,"SHADER %s: %s\n",entry,(const char*)err->GetBufferPointer());err->Release();err=nullptr;}return SUCCEEDED(hr);};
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

static bool draw_impl(command_list*c,uint32_t n,uint32_t inst,uint32_t first,uint32_t fi,bool indexed,int32_t vertex_offset){
 if(internal)return false;++all_draws;if(!enabled.load(std::memory_order_relaxed)||!isdx(c->get_device()))return false;
 State saved;resource_view motion={0},depth_view={0};resource target={0};resource_desc desc;GraphicsSettings cfg;format fmt=format::unknown;
 {std::lock_guard<std::mutex>l(mx);auto i=lists.find(c);if(i==lists.end())return false;auto&s=i->second;
 if(s.target){++scene_draws;if(indexed)++indexed_draws;}
 if(inst!=1||(indexed?n!=6:(n!=3&&n!=4&&n!=6))){if(s.target){++blocked;native_status="Blocked: unexpected scene draw dimensions";}return false;}
 if(s.depth_pass){auto rr=bound_resource(c,s,false,0,10,descriptor_type::shader_resource_view);auto tt=textures.find(rr.handle);if(tt!=textures.end()&&(tt->second.desc.texture.format==format::r32_float||tt->second.desc.texture.format==format::r32_typeless||tt->second.desc.texture.format==format::d32_float))depth_seen[rr.handle]=frame;}
 if(!s.target)return false;
 if(s.rt.size()!=1||s.ds.handle){++blocked;native_status="Blocked: scene RTV/DSV layout";if(dmc_log&&last_reason_frame!=frame&&frame%120==0){last_reason_frame=frame;fprintf(dmc_log,"SCENE_LAYOUT rt=%zu ds=%llx indexed=%u n=%u\n",s.rt.size(),(unsigned long long)s.ds.handle,unsigned(indexed),n);}return false;}
 auto v=views.find(s.rt[0].handle);if(v==views.end()){++blocked;native_status="Blocked: untracked scene view";return false;}auto t=textures.find(v->second.handle);if(t==textures.end()){++blocked;native_status="Blocked: untracked scene resource";return false;}auto&d=t->second.desc;
 if(d.texture.width<640||d.texture.height<360||d.texture.samples!=1||d.texture.levels!=1||d.texture.depth_or_layers!=1){++blocked;native_status="Blocked: scene resource dimensions";return false;}++hits;
 if(last_frame==frame)return false;
 if(s.inside||s.unsupported||s.vp.empty()||s.scissors.empty()||s.tables.empty()||(indexed&&!s.ib.handle)){++blocked;native_status=s.inside?"Blocked: inside render pass":s.unsupported?"Blocked: unsupported root state":s.vp.empty()?"Blocked: missing viewport":s.scissors.empty()?"Blocked: missing scissor":s.tables.empty()?"Blocked: missing descriptor tables":"Blocked: missing index buffer";return false;}
 cfg=settings;target=v->second;desc=d;auto rawfmt=c->get_device()->get_resource_view_desc(s.rt[0]).format;
 fmt=rawfmt==format::unknown?format_to_default_typed(d.texture.format):rawfmt;
 static unsigned last_raw=~0u,last_res=~0u;
 if(last_raw!=unsigned(rawfmt)||last_res!=unsigned(d.texture.format)){last_raw=unsigned(rawfmt);last_res=unsigned(d.texture.format);if(dmc_log){fprintf(dmc_log,"SCENE_FORMAT view=%u resource=%u resolved=%u usage=%x\n",last_raw,last_res,unsigned(fmt),unsigned(d.usage));fflush(dmc_log);}}
 if(fmt!=format::b8g8r8a8_unorm&&fmt!=format::r8g8b8a8_unorm&&fmt!=format::r10g10b10a2_unorm&&fmt!=format::r16g16b16a16_float&&fmt!=format::r11g11b10_float&&fmt!=format::r8g8b8a8_unorm_srgb&&fmt!=format::b8g8r8a8_unorm_srgb&&fmt!=format::b8g8r8x8_unorm&&fmt!=format::b8g8r8x8_unorm_srgb&&fmt!=format::r16g16b16a16_unorm&&fmt!=format::r32g32b32a32_float){++blocked;native_status="Blocked: unsupported color format (see SCENE_FORMAT in log)";return false;}
 if(format_to_typeless(fmt)!=format_to_typeless(d.texture.format)){++blocked;native_status="Blocked: incompatible view/resource formats";return false;}
 auto choose=[&](const std::unordered_map<uint64_t,unsigned>&seen)->resource_view{resource_view selected={0};uint64_t best=0;bool tie=false;auto pi=pending.find(c);
 for(auto&m:seen){if(frame!=m.second)continue;auto x=textures.find(m.first);if(x==textures.end()||!x->second.srv.handle)continue;
 bool readable=false;if(pi!=pending.end()){auto z=pi->second.find(m.first);if(z!=pi->second.end())readable=z->second==resource_usage::shader_resource;else{auto a=submitted.find(m.first);readable=a!=submitted.end()&&a->second.q==graphics_queue&&frame-a->second.frame<=1&&a->second.state==resource_usage::shader_resource;}}else{auto a=submitted.find(m.first);readable=a!=submitted.end()&&a->second.q==graphics_queue&&frame-a->second.frame<=1&&a->second.state==resource_usage::shader_resource;}
 auto&z=x->second.desc.texture;if(!readable||z.width<640||z.width<=z.height||uint64_t(z.width)*d.texture.height!=uint64_t(z.height)*d.texture.width||z.samples!=1||z.levels!=1||z.depth_or_layers!=1)continue;auto area=uint64_t(z.width)*z.height;if(area>best){best=area;selected=x->second.srv;tie=false;}else if(area==best)tie=true;}return tie?resource_view{0}:selected;};
 if(cfg.enabled_mb>.5||cfg.debug>.5)motion=choose(motion_seen);if(cfg.ao>0)depth_view=choose(depth_seen);
 if(!motion.handle&&(cfg.enabled_mb>.5||cfg.debug>.5)&&cfg.bloom==0&&cfg.ca==0&&cfg.vignette==0&&cfg.exposure==0&&cfg.contrast==1&&cfg.saturation==1&&cfg.temperature==0&&!depth_view.handle){native_status="Waiting for verified velocity";return false;}
 if(cfg.enabled_mb==0&&cfg.debug==0&&cfg.bloom==0&&cfg.ca==0&&cfg.vignette==0&&cfg.exposure==0&&cfg.contrast==1&&cfg.saturation==1&&cfg.temperature==0&&!depth_view.handle){native_status="No active effect";return false;}
 saved=s;last_frame=frame;
 }
 internal=true;
 // Serialize native cache access separately from event tracking; callbacks ignore internal work.
 static std::mutex native_mutex;std::lock_guard<std::mutex>nl(native_mutex);
 if(!native_targets.count(target.handle)&&native_targets.size()>=8){internal=false;std::lock_guard<std::mutex>l(mx);++blocked;native_status="Scene target cache limit; restart after resolution changes";return false;}auto&x=native_targets[target.handle];
 if(!x.pipe.handle&&!x.failed){if(!create_native(x,c->get_device(),fmt,desc)){release_native(x);x=Native{};x.failed=true;}}
 if(x.failed||!x.srv.handle||x.fmt!=fmt){internal=false;std::lock_guard<std::mutex>l(mx);++blocked;native_status="Native pipeline creation failed; original draw retained";return false;}
 if(indexed)c->draw_indexed(n,inst,first,vertex_offset,fi);else c->draw(n,inst,first,fi);
 resource rr[]={target,x.copy};resource_usage before[]={resource_usage::render_target,resource_usage::shader_resource};resource_usage after[]={resource_usage::copy_source,resource_usage::copy_dest};
 c->barrier(2,rr,before,after);c->copy_resource(target,x.copy);c->barrier(2,rr,after,before);
 c->bind_pipeline(pipeline_stage::all_graphics,x.pipe);
 c->bind_render_targets_and_depth_stencil(1,saved.rt.data(),{0});
 viewport vp{};vp.width=float(desc.texture.width);vp.height=float(desc.texture.height);vp.max_depth=1;rect sc{0,0,int32_t(desc.texture.width),int32_t(desc.texture.height)};c->bind_viewports(0,1,&vp);c->bind_scissor_rects(0,1,&sc);c->bind_pipeline_state(dynamic_state::primitive_topology,uint32_t(primitive_topology::triangle_list));
 cfg.hdr=(fmt==format::r11g11b10_float||fmt==format::r16g16b16a16_float||fmt==format::r32g32b32a32_float)?1.f:0.f;cfg.velocity_ready=motion.handle?1.f:0.f;cfg.width=float(desc.texture.width);cfg.height=float(desc.texture.height);cfg.depth_ready=depth_view.handle?1.f:0.f;resource_view srvs[]={x.srv,motion.handle?motion:x.srv,depth_view.handle?depth_view:x.srv};
 descriptor_table_update update{};update.count=3;update.type=descriptor_type::shader_resource_view;update.descriptors=srvs;
 c->push_descriptors(shader_stage::pixel,x.layout,1,update);c->push_constants(shader_stage::pixel,x.layout,0,0,28,&cfg);c->draw(3,1,0,0);
 restore(c,saved);internal=false;{std::lock_guard<std::mutex>l(mx);++applied;if(motion.handle)++mb_hits;native_status=motion.handle?"Scene graphics + velocity":"Scene graphics (velocity not available)";}return true;
}
static bool draw(command_list*c,uint32_t n,uint32_t inst,uint32_t first,uint32_t fi){return draw_impl(c,n,inst,first,fi,false,0);}
static bool indexed(command_list*c,uint32_t n,uint32_t inst,uint32_t first,int32_t base,uint32_t fi){return draw_impl(c,n,inst,first,fi,true,base);}
static void report_locked(const char* origin){
 if(!dmc_log)return;fprintf(dmc_log,"%s api=%x (%s) raw_present=%llu effect_present=%llu total_pipelines=%llu total_draws=%llu total_dispatches=%llu frame=%u matched=%u applied=%u blocked=%u velocity=%u status=%s\n",origin,api_seen.load(),api_name(api_seen.load()),raw_presents.load(),effect_presents.load(),all_pipelines.load(),all_draws.load(),all_dispatches.load(),frame,hits,applied,blocked,mb_hits,native_status);
 fprintf(dmc_log,"DIAG target_pipelines=%u binds=%u draws=%u indexed=%u velocity_dispatch=%u\n",scene_pipelines,scene_binds,scene_draws,indexed_draws,velocity_dispatches);fflush(dmc_log);
}
static void raw_present(command_queue*q,swapchain*sc,const rect*,const rect*,uint32_t,const rect*){
 if(!q||!sc)return;auto n=++raw_presents;auto*d=q->get_device();if(d)api_seen=unsigned(d->get_api());std::lock_guard<std::mutex>l(mx);
 if(isdx(d)&&effect_presents.load()==0){graphics_queue=q;++frame;}
 if(n==1||n%120==0)report_locked("RAW_PRESENT");
}
static void present(effect_runtime*r){auto n=++effect_presents;auto*d=r->get_device();if(d)api_seen=unsigned(d->get_api());std::lock_guard<std::mutex>l(mx);if(isdx(d)){graphics_queue=r->get_command_queue();++frame;}if(n==1||n%120==0)report_locked("EFFECT_PRESENT");}
static void overlay(effect_runtime*r){auto*d=r->get_device();if(d)api_seen=unsigned(d->get_api());std::lock_guard<std::mutex>l(mx);static bool first=true;if(first){report_locked("OVERLAY");first=false;}ImGui::TextUnformatted("DMC5 Motivated Enhanced v0.3 | Native Graphics");
 ImGui::Text("API %s | raw %llu | effects %llu",api_name(api_seen.load()),raw_presents.load(),effect_presents.load());
 ImGui::Text("All pipelines %llu | draws %llu | dispatch %llu",all_pipelines.load(),all_draws.load(),all_dispatches.load());
 if(!isdx(d)){ImGui::TextWrapped("DX12 required for this experimental renderer. No rendering changes on this API.");return;}
 bool e=enabled.load();if(ImGui::Checkbox("Enable pre-HUD graphics",&e))enabled=e;
 ImGui::TextWrapped("%s",native_status);ImGui::Text("Matched %u | applied %u | blocked %u | velocity %u",hits,applied,blocked,mb_hits);
 ImGui::Text("Pipelines %u | binds %u | draws %u | indexed %u",scene_pipelines,scene_binds,scene_draws,indexed_draws);ImGui::Text("Velocity dispatches %u",velocity_dispatches);
 if(ImGui::Button("Reset graphics"))settings=GraphicsSettings{};
 auto toggle=[](const char*name,float&v){bool b=v>.5;if(ImGui::Checkbox(name,&b))v=b?1.f:0.f;};
 toggle("Vector motion blur",settings.enabled_mb);int q=settings.samples>20?1:0;if(ImGui::Combo("Quality",&q,"Performance (16)\0Quality (24)\0"))settings.samples=q?24.f:16.f;
 ImGui::SliderFloat("Shutter speed",&settings.shutter,0,1);ImGui::SliderFloat("Vector scale",&settings.scale,0,8);toggle("UV vector units (experimental)",settings.vector_uv);ImGui::SliderFloat("Maximum pixels",&settings.maxpx,1,64);ImGui::SliderFloat("Velocity rejection",&settings.rejection,0,1);toggle("Flip Y",settings.flip);toggle("Velocity debug",settings.debug);
 ImGui::Separator();ImGui::SliderFloat("Contact AO (experimental)",&settings.ao,0,2);ImGui::SliderFloat("AO radius (pixels)",&settings.ao_radius,1,24);ImGui::SliderFloat("AO raw depth bias",&settings.ao_bias,.0001f,.02f,"%.4f");toggle("Reverse depth",settings.reverse_depth);ImGui::Separator();ImGui::SliderFloat("Soft bloom",&settings.bloom,0,2);ImGui::SliderFloat("Bloom threshold",&settings.threshold,0,1);ImGui::SliderFloat("Bloom radius",&settings.radius,1,20);ImGui::SliderFloat("Chromatic aberration",&settings.ca,0,3);ImGui::SliderFloat("Vignette",&settings.vignette,0,1);
 ImGui::SliderFloat("Exposure",&settings.exposure,-1,1);ImGui::SliderFloat("Contrast",&settings.contrast,.5,1.5);ImGui::SliderFloat("Saturation",&settings.saturation,0,2);ImGui::SliderFloat("Temperature",&settings.temperature,-1,1);
 ImGui::TextDisabled("No external FX; no capture hooks; Hash-gated scene-only experiment; AO is not full GTAO.");
}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;wchar_t p[MAX_PATH];DWORD n=GetModuleFileNameW(m,p,MAX_PATH);if(n&&n<MAX_PATH){std::wstring path(p,n);path.resize(path.find_last_of(L'.'));dmc_log=_wfopen((path+L".log").c_str(),L"w");}if(dmc_log){fprintf(dmc_log,"DMC5 Motivated Enhanced v0.3; API-independent diagnostics; raw present fallback; all shader descriptors\n");fflush(dmc_log);}
using reshade::addon_event;
#define REG(e,f) reshade::register_event<addon_event::e>(f)
REG(init_device,init_device);REG(present,raw_present);REG(init_resource,init_res);REG(destroy_resource,destroy_res);REG(init_resource_view,init_view);REG(destroy_resource_view,destroy_view);REG(init_pipeline,init_pipe);REG(destroy_pipeline,destroy_pipe);REG(reset_command_list,reset);REG(destroy_command_list,reset);REG(bind_pipeline,bind);REG(bind_render_targets_and_depth_stencil,rt);REG(begin_render_pass,begin);REG(end_render_pass,end);REG(bind_viewports,vp);REG(bind_scissor_rects,sc);REG(bind_pipeline_states,dyn);REG(bind_descriptor_tables,tables);REG(push_descriptors,push);REG(push_constants,constants);REG(bind_vertex_buffers,vb);REG(bind_index_buffer,ib);REG(barrier,barriers);REG(execute_command_list,execute);REG(update_descriptor_tables,update_descriptors);REG(copy_descriptor_tables,copy_descriptors);REG(dispatch,dispatch);REG(draw,draw);REG(draw_indexed,indexed);REG(reshade_present,present);
#undef REG
reshade::register_overlay("DMC5 Motivated Enhanced",overlay);
}else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("DMC5 Motivated Enhanced",overlay);reshade::unregister_addon(m);if(dmc_log)fclose(dmc_log);}return TRUE;}
