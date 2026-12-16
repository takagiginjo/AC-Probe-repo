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
using namespace reshade::api;
extern "C" __declspec(dllexport) const char *NAME="Legion Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Scene-only graphics experiment";
static std::mutex mx;
static FILE* legion_log=nullptr;
static std::atomic<bool> enabled{false};
static thread_local bool internal=false;
static unsigned frame=0,hits=0,applied=0,blocked=0,mb_hits=0,last_frame=~0u;
static constexpr uint64_t scene_hash=0x21a3a0d9f4563834ull;
static effect_runtime* runtime=nullptr;
static effect_technique technique={0};
static effect_uniform_variable ready_var={0};
static bool initialized=false;
static bool isdx(device*d){return d->get_api()==device_api::d3d12;}
struct Texture{resource_desc desc;resource_view srv={0};};
struct Table{shader_stage stage;pipeline_layout layout;uint32_t first;std::vector<descriptor_table> tables;std::vector<uint32_t> offsets;};
struct Push{shader_stage stage;pipeline_layout layout;uint32_t param;descriptor_table_update update;std::vector<buffer_range> buffers;};
struct Constants{shader_stage stage;pipeline_layout layout;uint32_t param,first;std::vector<uint32_t> data;};
struct VB{resource res;uint64_t offset;uint32_t stride;};
struct State{
 pipeline p={0};pipeline_stage stages=pipeline_stage::all_graphics;bool target=false,inside=false,unsupported=false;
 std::vector<resource_view> rt;resource_view ds={0};
 std::vector<viewport> vp;std::vector<rect> scissors;
 std::unordered_map<dynamic_state,uint32_t> dynamic;
 std::vector<Table> tables;std::vector<Push> pushes;std::vector<Constants> constants;
 std::unordered_map<uint32_t,VB> vb;resource ib={0};uint64_t iboff=0;uint32_t ibsize=0;
};
static std::unordered_map<command_list*,State> lists;
static std::unordered_map<uint64_t,bool> pipelines;
static std::unordered_map<uint64_t,Texture> textures;
static std::unordered_map<uint64_t,resource> views;
static std::unordered_map<uint64_t,unsigned> motion_seen;
static std::unordered_map<command_list*,std::unordered_map<uint64_t,resource_usage>> pending;
struct Motion{resource_usage state;command_queue*q;unsigned frame;};
static std::unordered_map<uint64_t,Motion> submitted;
static uint64_t hash(const void*p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static void init_res(device*d,const resource_desc&r,const subresource_data*,resource_usage,resource h){if(internal||!isdx(d)||r.type!=resource_type::texture_2d||r.texture.width<640||r.texture.height<360)return;std::lock_guard<std::mutex>l(mx);textures[h.handle]={r,{0}};}
static void destroy_res(device*d,resource h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);textures.erase(h.handle);submitted.erase(h.handle);motion_seen.erase(h.handle);}
static void init_view(device*d,resource r,resource_usage kind,const resource_view_desc&v,resource_view h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);auto i=textures.find(r.handle);if(i==textures.end())return;views[h.handle]=r;if((unsigned(kind)&unsigned(resource_usage::shader_resource))&&v.format==format::r16g16_float)i->second.srv=h;}
static void destroy_view(device*d,resource_view h){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);auto v=views.find(h.handle);if(v!=views.end()){auto t=textures.find(v->second.handle);if(t!=textures.end()&&t->second.srv.handle==h.handle)t->second.srv={0};views.erase(v);}}
static void init_pipe(device*d,pipeline_layout,uint32_t n,const pipeline_subobject*s,pipeline p){if(internal||!isdx(d))return;bool target=false;for(unsigned i=0;i<n;i++)if(s[i].type==pipeline_subobject_type::pixel_shader&&s[i].data&&s[i].count){auto&a=*(const shader_desc*)s[i].data;if(a.code&&a.code_size)target=hash(a.code,a.code_size)==scene_hash;}if(target){std::lock_guard<std::mutex>l(mx);pipelines[p.handle]=true;}}
static void destroy_pipe(device*d,pipeline p){if(internal||!isdx(d))return;std::lock_guard<std::mutex>l(mx);pipelines.erase(p.handle);}
static void reset(command_list*c){if(internal)return;std::lock_guard<std::mutex>l(mx);lists.erase(c);pending.erase(c);}
static void bind(command_list*c,pipeline_stage stage,pipeline p){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(unsigned(stage)&unsigned(pipeline_stage::pixel_shader)){auto&s=lists[c];s.p=p;s.stages=stage;s.target=pipelines.count(p.handle)!=0;}}
static void rt(command_list*c,uint32_t n,const resource_view*v,resource_view ds){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];s.rt.clear();if(n&&v)s.rt.assign(v,v+n);s.ds=ds;if(n>=5&&v){auto a=views.find(v[4].handle);if(a!=views.end()){auto t=textures.find(a->second.handle);if(t!=textures.end()&&(t->second.desc.texture.format==format::r16g16_float||t->second.desc.texture.format==format::r16g16_typeless))motion_seen[a->second.handle]=frame;}}}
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
static void barriers(command_list*c,uint32_t n,const resource*r,const resource_usage*,const resource_usage*next){if(internal||!isdx(c->get_device())||!next)return;std::lock_guard<std::mutex>l(mx);for(unsigned i=0;i<n;i++){auto t=textures.find(r[i].handle);if(t==textures.end())continue;auto f=t->second.desc.texture.format;if(f!=format::r16g16_float&&f!=format::r16g16_typeless)continue;pending[c][r[i].handle]=next[i];}}
static void execute(command_queue*q,command_list*c){if(internal||!isdx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto i=pending.find(c);if(i!=pending.end())for(auto&p:i->second)submitted[p.first]={p.second,q,frame};}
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
static bool draw(command_list*c,uint32_t n,uint32_t inst,uint32_t first,uint32_t fi){
 if(internal||!enabled.load(std::memory_order_relaxed)||n!=4||inst!=1||!isdx(c->get_device()))return false;
 State saved;effect_runtime*rtm=nullptr;effect_technique tech={0};effect_uniform_variable ready={0};resource_view motion={0};
 {std::lock_guard<std::mutex>l(mx);auto i=lists.find(c);if(i==lists.end())return false;auto&s=i->second;
 if(!s.target||s.rt.size()!=1||s.ds.handle)return false;auto v=views.find(s.rt[0].handle);if(v==views.end())return false;auto t=textures.find(v->second.handle);if(t==textures.end())return false;auto&d=t->second.desc;
 if(d.texture.width!=1920||d.texture.height!=1080||d.texture.samples!=1)return false;++hits;
 if(s.inside||s.unsupported||!runtime||!initialized||!technique.handle||last_frame==frame||s.vp.empty()||s.scissors.empty()||s.tables.empty()){++blocked;return false;}
 rtm=runtime;tech=technique;ready=ready_var;if(rtm->get_device()!=c->get_device()){++blocked;return false;}
 // Only sample a known shader-readable RG16 resource on the runtime queue. No state transitions.
 uint64_t best=0;for(auto&p:submitted){auto x=textures.find(p.first);auto seen=motion_seen.find(p.first);if(seen==motion_seen.end()||frame-seen->second>1||x==textures.end()||!x->second.srv.handle||p.second.q!=rtm->get_command_queue()||frame-p.second.frame>1||p.second.state!=resource_usage::shader_resource)continue;
 auto&z=x->second.desc.texture;if(z.width<640||z.width<=z.height||z.samples!=1||z.levels!=1||z.depth_or_layers!=1)continue;
 auto a=uint64_t(z.width)*z.height;if(a>best){best=a;motion=x->second.srv;}}
 // Avoid using ambiguous velocity if more than one same-size candidate exists; optical validation still required.
 saved=s;last_frame=frame;++applied;if(motion.handle)++mb_hits;
 }
 internal=true;c->draw(n,inst,first,fi);
 bool ok=motion.handle!=0;rtm->update_texture_bindings("LEGION_VELOCITY",motion,motion);if(ready.handle)rtm->set_uniform_value_bool(ready,&ok,1);
 rtm->render_technique(tech,c,saved.rt[0],saved.rt[0]);restore(c,saved);internal=false;return true;
}
static void reload(effect_runtime*r){if(!isdx(r->get_device()))return;auto t=r->find_technique("LegionGraphics.fx","LegionGraphicsLab");auto u=r->find_uniform_variable("LegionGraphics.fx","VelocityReady");if(t.handle&&r->get_technique_state(t))r->set_technique_state(t,false);std::lock_guard<std::mutex>l(mx);runtime=r;technique=t;ready_var=u;initialized=t.handle&&u.handle;}
static void destroy_runtime(effect_runtime*r){std::lock_guard<std::mutex>l(mx);if(runtime==r){runtime=nullptr;initialized=false;technique={0};ready_var={0};enabled=false;}}
static bool prevent_final(effect_runtime*r,effect_technique t,bool value){std::lock_guard<std::mutex>l(mx);return value&&r==runtime&&t.handle==technique.handle;}
static void present(effect_runtime*r){if(!isdx(r->get_device()))return;bool needs=false;{std::lock_guard<std::mutex>l(mx);needs=runtime!=r||!initialized;}if(needs)reload(r);std::lock_guard<std::mutex>l(mx);++frame;if(legion_log&&frame%120==0){fprintf(legion_log,"FRAME %u enabled=%u hits=%u applied=%u blocked=%u velocity=%u\n",frame,unsigned(enabled.load()),hits,applied,blocked,mb_hits);fflush(legion_log);}}
static void overlay(effect_runtime*){std::lock_guard<std::mutex>l(mx);ImGui::TextUnformatted("Legion Enhanced v0.10 | Scene-only experiment");bool e=enabled.load();if(ImGui::Checkbox("Enable pre-HUD graphics",&e))enabled=e;ImGui::Text("Effect loaded: %s",initialized?"yes":"no");ImGui::Text("Matched %u | applied %u | blocked %u | velocity %u",hits,applied,blocked,mb_hits);ImGui::TextWrapped("Keep LegionGraphicsLab unchecked in Home; edit its uniforms there. No final-frame fallback. Ctrl+F6 removed.");}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;wchar_t p[MAX_PATH];DWORD n=GetModuleFileNameW(m,p,MAX_PATH);if(n&&n<MAX_PATH){std::wstring path(p,n);path.resize(path.find_last_of(L'.'));legion_log=_wfopen((path+L".log").c_str(),L"w");}if(legion_log){fprintf(legion_log,"Legion Enhanced v0.10 scene-only; capture removed\n");fflush(legion_log);}
using reshade::addon_event;
#define REG(e,f) reshade::register_event<addon_event::e>(f)
REG(init_resource,init_res);REG(destroy_resource,destroy_res);REG(init_resource_view,init_view);REG(destroy_resource_view,destroy_view);REG(init_pipeline,init_pipe);REG(destroy_pipeline,destroy_pipe);REG(reset_command_list,reset);REG(destroy_command_list,reset);REG(bind_pipeline,bind);REG(bind_render_targets_and_depth_stencil,rt);REG(begin_render_pass,begin);REG(end_render_pass,end);REG(bind_viewports,vp);REG(bind_scissor_rects,sc);REG(bind_pipeline_states,dyn);REG(bind_descriptor_tables,tables);REG(push_descriptors,push);REG(push_constants,constants);REG(bind_vertex_buffers,vb);REG(bind_index_buffer,ib);REG(barrier,barriers);REG(execute_command_list,execute);REG(draw,draw);REG(reshade_reloaded_effects,reload);REG(destroy_effect_runtime,destroy_runtime);REG(reshade_set_technique_state,prevent_final);REG(reshade_present,present);
#undef REG
reshade::register_overlay("Legion Enhanced",overlay);
}else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("Legion Enhanced",overlay);reshade::unregister_addon(m);if(legion_log)fclose(legion_log);}return TRUE;}
