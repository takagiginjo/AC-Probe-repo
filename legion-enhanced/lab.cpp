#include <windows.h>
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <string>
using namespace reshade::api;
extern "C" __declspec(dllexport) const char *NAME="Legion Enhanced Graphics Lab";
extern "C" __declspec(dllexport) const char *DESCRIPTION="DX12 pass isolation and velocity resource diagnostics.";
static std::mutex mx;
static FILE *logfile=nullptr;
static unsigned frame=0,mode=0,skipped=0,trace=0;
static bool armed=false;
static bool preview=false;
static unsigned matches[6]={};
static unsigned armed_frames=0;
static unsigned last_velocity_frame=0;
static resource_view velocity_srv={0};
static resource velocity_resource={0};
static std::unordered_map<uint64_t,resource_usage> usage;
static constexpr uint64_t targets[]={0,0xaaf7a2f7a87a1e09ull,0x39e2d27e4ef2cea4ull,0x0d4098625b7a4876ull,0x10da50ef85abedc3ull,0x450400e43b532bb9ull};
static const char* names[]={"Off","Lighting candidate","Color conversion candidate","Downsample candidate","HDR filter candidate","Temporal candidate"};
struct Pipe{uint64_t ps=0,cs=0;};
struct State{uint64_t ps=0,cs=0;std::vector<resource_view> rt;};
static std::unordered_map<uint64_t,Pipe> pipes;
static std::unordered_map<command_list*,State> lists;
static std::unordered_map<uint64_t,resource_desc> textures;
static std::unordered_map<uint64_t,resource> views;
static std::unordered_set<uint64_t> velocity,seen;
static bool dx(device*d){return d->get_api()==device_api::d3d12;}
static uint64_t hash(const void*p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static void init_res(device*d,const resource_desc&r,const subresource_data*,resource_usage,resource h){if(!dx(d)||r.type!=resource_type::texture_2d||r.texture.width<640||r.texture.height<360)return;std::lock_guard<std::mutex>l(mx);textures[h.handle]=r;}
static void destroy_res(device*d,resource r){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);textures.erase(r.handle);velocity.erase(r.handle);usage.erase(r.handle);if(velocity_resource.handle==r.handle){velocity_srv={0};velocity_resource={0};}}
static void init_view(device*d,resource r,resource_usage kind,const resource_view_desc&desc,resource_view h){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);views.erase(h.handle);if(textures.count(r.handle))views[h.handle]=r;}
static void destroy_view(device*d,resource_view v){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);views.erase(v.handle);}
static void init_pipe(device*d,pipeline_layout,uint32_t n,const pipeline_subobject*s,pipeline p){if(!dx(d))return;Pipe q{};for(unsigned i=0;i<n;i++){if(!s[i].data||!s[i].count)continue;bool ps=s[i].type==pipeline_subobject_type::pixel_shader,cs=s[i].type==pipeline_subobject_type::compute_shader;if(!ps&&!cs)continue;auto&a=*(const shader_desc*)s[i].data;if(!a.code||!a.code_size)continue;auto h=hash(a.code,a.code_size);if(ps)q.ps=h;else q.cs=h;}std::lock_guard<std::mutex>l(mx);pipes[p.handle]=q;}
static void destroy_pipe(device*d,pipeline p){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);pipes.erase(p.handle);}
static void bind(command_list*c,pipeline_stage stage,pipeline p){if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];auto i=pipes.find(p.handle);Pipe q=i==pipes.end()?Pipe{}:i->second;if(unsigned(stage)&unsigned(pipeline_stage::pixel_shader))s.ps=q.ps;if(unsigned(stage)&unsigned(pipeline_stage::compute_shader))s.cs=q.cs;}
static void reset(command_list*c){std::lock_guard<std::mutex>l(mx);lists.erase(c);}
static void rt(command_list*c,uint32_t n,const resource_view*v,resource_view){if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];s.rt.clear();if(v&&n)s.rt.assign(v,v+n);}
static bool pass(command_list*c,bool compute,bool full){if(!dx(c->get_device()))return false;std::lock_guard<std::mutex>l(mx);auto i=lists.find(c);if(i==lists.end())return false;auto&s=i->second;uint64_t h=compute?s.cs:s.ps;if(!h)return false;
 if(!compute&&s.rt.size()>=5){auto v=views.find(s.rt[4].handle);if(v!=views.end()){auto t=textures.find(v->second.handle);if(t!=textures.end()){auto &r=t->second;if(r.texture.format==format::r16g16_typeless||r.texture.format==format::r16g16_float){last_velocity_frame=frame;if(velocity.insert(v->second.handle).second&&logfile)fprintf(logfile,"VELOCITY frame=%u res=%llx %ux%u shader=%016llx\n",frame,(unsigned long long)v->second.handle,r.texture.width,r.texture.height,(unsigned long long)h);}}}}
 if(full&&!compute&&trace<3000&&logfile){for(auto r:s.rt){auto v=views.find(r.handle);if(v==views.end())continue;auto t=textures.find(v->second.handle);if(t==textures.end())continue;auto key=h^(v->second.handle*0x9e3779b97f4a7c15ull);if(seen.insert(key).second){++trace;fprintf(logfile,"FULLSCREEN frame=%u shader=%016llx res=%llx %ux%u fmt=%u\n",frame,(unsigned long long)h,(unsigned long long)v->second.handle,t->second.texture.width,t->second.texture.height,unsigned(t->second.texture.format));}}}
 // Explicit opt-in, only exact known shader hashes, only direct fullscreen draws or dispatches.
 for(unsigned k=1;k<6;k++)if(h==targets[k]&&(compute||full))++matches[k];
 if(armed&&mode>0&&h==targets[mode]&&(compute||full)){++skipped;return true;}return false;
}
static bool draw(command_list*c,uint32_t n,uint32_t inst,uint32_t,uint32_t){return pass(c,false,inst==1&&(n==3||n==4||n==6));}
static bool indexed(command_list*c,uint32_t n,uint32_t inst,uint32_t,int32_t,uint32_t){return pass(c,false,inst==1&&n==6);}
static bool dispatch(command_list*c,uint32_t,uint32_t,uint32_t){return pass(c,true,true);}
static void barrier(command_list*c,uint32_t n,const resource*r,const resource_usage*old,const resource_usage*next){if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(!logfile||trace>=3000||!old||!next)return;for(unsigned i=0;i<n;i++){if(!velocity.count(r[i].handle))continue;usage[r[i].handle]=next[i];uint64_t k=r[i].handle^(uint64_t(unsigned(old[i]))<<32)^uint64_t(unsigned(next[i]));if(seen.insert(k).second){++trace;fprintf(logfile,"VELOCITY_BARRIER frame=%u res=%llx old=%x new=%x\n",frame,(unsigned long long)r[i].handle,unsigned(old[i]),unsigned(next[i]));}}}
static void overlay(effect_runtime*){
 std::lock_guard<std::mutex>l(mx);
 ImGui::TextUnformatted("Legion Enhanced v0.2 | DX12 Graphics Lab");
 int m=int(mode);if(ImGui::Combo("Native shader candidate",&m,names,6)){mode=unsigned(m);armed=false;}
 if(mode==0)armed=false;
 if(ImGui::Checkbox("Suppress selected pass (experimental)",&armed)&&mode==0)armed=false;
 ImGui::Text("Suppressed commands: %u",skipped);
 for(unsigned k=1;k<6;k++)ImGui::Text("%s: %u matches",names[k],matches[k]);
 ImGui::Separator();
 ImGui::Text("Velocity targets: %zu | last seen frame: %u",velocity.size(),last_velocity_frame);
 for(auto h:velocity){auto t=textures.find(h);if(t==textures.end())continue;auto u=usage.find(h);
 ImGui::Text("%llx | %ux%u | state %x",(unsigned long long)h,t->second.texture.width,t->second.texture.height,u==usage.end()?0:unsigned(u->second));}
 ImGui::TextWrapped("Velocity metadata only. Pixel visualization requires a synchronized capture.");
 ImGui::TextWrapped("Shader suppression can corrupt rendering. Disable before continuing gameplay.");
}
static void present(effect_runtime*){std::lock_guard<std::mutex>l(mx);++frame;if(armed){if(++armed_frames>=60){armed=false;armed_frames=0;if(logfile)fprintf(logfile,"AUTO_DISARM after 60 frames\n");}}else armed_frames=0;static bool prev1=false,prev2=false;bool k1=(GetAsyncKeyState(VK_F9)&0x8000)!=0,k2=(GetAsyncKeyState(VK_F10)&0x8000)!=0;if(k1&&!prev1){armed=false;mode=(mode+1)%6;if(logfile)fprintf(logfile,"SELECT %u %s (disarmed)\n",mode,names[mode]);}if(k2&&!prev2){armed=mode!=0&&!armed;if(logfile)fprintf(logfile,"ARM %u %s\n",unsigned(armed),names[mode]);}prev1=k1;prev2=k2;if(logfile&&frame%120==0){fprintf(logfile,"FRAME %u mode=%u armed=%u skipped=%u velocity=%zu trace=%u\n",frame,mode,unsigned(armed),skipped,velocity.size(),trace);fflush(logfile);}}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;wchar_t path[MAX_PATH];DWORD n=GetModuleFileNameW(m,path,MAX_PATH);if(n&&n<MAX_PATH){std::wstring p(path,n);p.resize(p.find_last_of(L'.'));logfile=_wfopen((p+L".log").c_str(),L"w");}if(logfile){fprintf(logfile,"Legion Enhanced v0.2 Graphics Lab | F9 select, F10 toggle, defaults off\n");fflush(logfile);}using reshade::addon_event;
reshade::register_event<addon_event::init_resource>(init_res);
reshade::register_event<addon_event::destroy_resource>(destroy_res);
reshade::register_event<addon_event::init_resource_view>(init_view);
reshade::register_event<addon_event::destroy_resource_view>(destroy_view);
reshade::register_event<addon_event::init_pipeline>(init_pipe);
reshade::register_event<addon_event::destroy_pipeline>(destroy_pipe);
reshade::register_event<addon_event::bind_pipeline>(bind);
reshade::register_event<addon_event::reset_command_list>(reset);
reshade::register_event<addon_event::destroy_command_list>(reset);
reshade::register_event<addon_event::bind_render_targets_and_depth_stencil>(rt);
reshade::register_event<addon_event::draw>(draw);
reshade::register_event<addon_event::draw_indexed>(indexed);
reshade::register_event<addon_event::dispatch>(dispatch);
reshade::register_event<addon_event::barrier>(barrier);
reshade::register_event<addon_event::reshade_present>(present);
reshade::register_overlay("Legion Enhanced",overlay);
}else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("Legion Enhanced",overlay);reshade::unregister_addon(m);if(logfile)fclose(logfile);}return TRUE;}
