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
#include <algorithm>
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
static std::unordered_map<uint64_t,std::vector<unsigned char>> bytecode;
static size_t cached_bytes=0;
static unsigned binding_lines=0;
static bool capture_requested=false,capturing=false;
static unsigned capture_start=0,capture_count=0,capture_serial=0,capture_error=0;
static FILE* capture_file=nullptr;
static std::wstring capture_dir;
static std::unordered_set<uint64_t> capture_shaders;
static std::unordered_set<uint64_t> capture_passes;
static void begin_capture(){
 armed=false;capture_requested=false;capture_error=0;capture_count=0;binding_lines=0;capture_shaders.clear();capture_passes.clear();
 wchar_t exe[32768]={};DWORD n=GetModuleFileNameW(nullptr,exe,32768);std::wstring path;if(n&&n<32768){path.assign(exe,n);auto pos=path.find_last_of(L"\\/");if(pos!=std::wstring::npos)path.resize(pos+1);else path.clear();}
 wchar_t name[100];swprintf(name,100,L"Legion-Capture-%llu-%u",(unsigned long long)GetTickCount64(),++capture_serial);capture_dir=path+name;
 if(!CreateDirectoryW(capture_dir.c_str(),nullptr)){DWORD err=GetLastError();if(err!=ERROR_ALREADY_EXISTS){capture_error=err;return;}}
 capture_file=_wfopen((capture_dir+L"\\passes.txt").c_str(),L"w");if(!capture_file){capture_error=ERROR_OPEN_FAILED;return;}
 capturing=true;capture_start=frame;fprintf(capture_file,"DX12 capture: shader bytecode, RT/DSV, SRV/UAV/CBV binding metadata; no GPU readback. Frame %u\n",frame);if(logfile){fprintf(logfile,"CAPTURE START %u\n",frame);fflush(logfile);}
}
static void finish_capture(){if(capture_file){fprintf(capture_file,"END passes=%u shaders=%zu\n",capture_count,capture_shaders.size());fclose(capture_file);capture_file=nullptr;}capturing=false;if(logfile){fprintf(logfile,"CAPTURE END passes=%u shaders=%zu\n",capture_count,capture_shaders.size());fflush(logfile);}}
struct Range{unsigned param,binding,count,type;};
struct Table{uint64_t layout=0;descriptor_table table={0};};
struct Entry{uint64_t res=0;unsigned fmt=0,type=0;uint64_t offset=0,size=0;};
struct State{uint64_t ps=0,cs=0;std::vector<resource_view> rt;resource_view depth={0};std::unordered_map<unsigned,Table> graphics_tables,compute_tables;std::unordered_map<uint64_t,Entry> graphics_push,compute_push;};
static std::unordered_map<uint64_t,std::vector<Range>> layouts;
static std::unordered_map<uint64_t,std::unordered_map<uint32_t,Entry>> heaps;
static std::unordered_map<uint64_t,unsigned> view_formats;
static std::unordered_map<uint64_t,uint64_t> buffers;
static bool location(device*d,descriptor_table t,unsigned binding,descriptor_heap&heap,uint32_t&offset){if(!t.handle)return false;d->get_descriptor_heap_offset(t,binding,0,&heap,&offset);return heap.handle!=0;}
static std::unordered_map<uint64_t,Pipe> pipes;
static std::unordered_map<command_list*,State> lists;
static std::unordered_map<uint64_t,resource_desc> textures;
static std::unordered_map<uint64_t,resource> views;
static std::unordered_set<uint64_t> velocity,seen;
static bool dx(device*d){return d->get_api()==device_api::d3d12;}
static uint64_t hash(const void*p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static void init_res(device*d,const resource_desc&r,const subresource_data*,resource_usage,resource h){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);if(r.type==resource_type::buffer){buffers[h.handle]=r.buffer.size;return;}if(r.type==resource_type::texture_1d||r.type==resource_type::texture_2d||r.type==resource_type::texture_3d)textures[h.handle]=r;}
static void destroy_res(device*d,resource r){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);textures.erase(r.handle);buffers.erase(r.handle);velocity.erase(r.handle);usage.erase(r.handle);if(velocity_resource.handle==r.handle){velocity_srv={0};velocity_resource={0};}}
static void init_view(device*d,resource r,resource_usage kind,const resource_view_desc&desc,resource_view h){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);views.erase(h.handle);view_formats.erase(h.handle);if(textures.count(r.handle)||buffers.count(r.handle)){views[h.handle]=r;view_formats[h.handle]=unsigned(desc.format);}}
static void destroy_view(device*d,resource_view v){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);views.erase(v.handle);view_formats.erase(v.handle);}
static void init_pipe(device*d,pipeline_layout,uint32_t n,const pipeline_subobject*s,pipeline p){if(!dx(d))return;Pipe q{};for(unsigned i=0;i<n;i++){if(!s[i].data||!s[i].count)continue;bool ps=s[i].type==pipeline_subobject_type::pixel_shader,cs=s[i].type==pipeline_subobject_type::compute_shader;if(!ps&&!cs)continue;auto&a=*(const shader_desc*)s[i].data;if(!a.code||!a.code_size)continue;auto h=hash(a.code,a.code_size);{std::lock_guard<std::mutex>l(mx);if(!bytecode.count(h)&&a.code_size<=4*1024*1024&&cached_bytes+a.code_size<=256*1024*1024){auto b=(const unsigned char*)a.code;bytecode[h].assign(b,b+a.code_size);cached_bytes+=a.code_size;}}if(ps)q.ps=h;else q.cs=h;}std::lock_guard<std::mutex>l(mx);pipes[p.handle]=q;}
static void destroy_pipe(device*d,pipeline p){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);pipes.erase(p.handle);}
static void bind(command_list*c,pipeline_stage stage,pipeline p){if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];auto i=pipes.find(p.handle);Pipe q=i==pipes.end()?Pipe{}:i->second;if(unsigned(stage)&unsigned(pipeline_stage::pixel_shader))s.ps=q.ps;if(unsigned(stage)&unsigned(pipeline_stage::compute_shader))s.cs=q.cs;}
static void reset(command_list*c){std::lock_guard<std::mutex>l(mx);lists.erase(c);}
static void rt(command_list*c,uint32_t n,const resource_view*v,resource_view depth){if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];s.rt.clear();s.depth=depth;if(v&&n)s.rt.assign(v,v+n);}

static bool tracked(descriptor_type t){return t==descriptor_type::shader_resource_view||t==descriptor_type::unordered_access_view||t==descriptor_type::constant_buffer;}
static void on_layout(device*d,uint32_t n,const pipeline_layout_param*p,pipeline_layout h){
 if(!dx(d))return;std::lock_guard<std::mutex>l(mx);auto&out=layouts[h.handle];out.clear();
 for(unsigned i=0;i<n;i++){auto add=[&](const descriptor_range&r){if(tracked(r.type))out.push_back({i,r.binding,std::min(r.count,256u),unsigned(r.type)});};
 if(p[i].type==pipeline_layout_param_type::descriptor_table)for(unsigned j=0;j<p[i].descriptor_table.count;j++)add(p[i].descriptor_table.ranges[j]);
 if(p[i].type==pipeline_layout_param_type::descriptor_table_with_flags)for(unsigned j=0;j<p[i].descriptor_table_with_flags.count;j++)add(p[i].descriptor_table_with_flags.ranges[j]);}}
static void destroy_layout(device*d,pipeline_layout h){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);layouts.erase(h.handle);}
static Entry entry(const descriptor_table_update&u,unsigned i){
 if(!u.descriptors)return {};
 if(u.type==descriptor_type::constant_buffer){auto&b=((const buffer_range*)u.descriptors)[i];return {b.buffer.handle,0,unsigned(u.type),b.offset,b.size};}
 if(u.type!=descriptor_type::shader_resource_view&&u.type!=descriptor_type::unordered_access_view)return {};
 auto v=((const resource_view*)u.descriptors)[i];auto it=views.find(v.handle);if(it==views.end())return {};
 auto f=view_formats.find(v.handle);return {it->second.handle,f==view_formats.end()?0:f->second,unsigned(u.type),0,0};
}
static bool on_update(device*d,uint32_t n,const descriptor_table_update*u){
 if(!dx(d))return false;std::lock_guard<std::mutex>l(mx);
 for(unsigned j=0;j<n;j++){auto&a=u[j];descriptor_heap heap={0};uint32_t offset=0;if(!location(d,a.table,a.binding,heap,offset))continue;
 auto&map=heaps[heap.handle];for(unsigned i=0;i<a.count;i++){map.erase(offset+i);auto e=entry(a,i);if(e.res)map[offset+i]=e;}}return false;
}
static bool on_copy(device*d,uint32_t n,const descriptor_table_copy*a){
 if(!dx(d))return false;std::lock_guard<std::mutex>l(mx);for(unsigned j=0;j<n;j++){auto&v=a[j];descriptor_heap sh={0},dh={0};uint32_t so=0,doo=0;if(!location(d,v.source_table,v.source_binding,sh,so)||!location(d,v.dest_table,v.dest_binding,dh,doo))continue;
 auto&src=heaps[sh.handle];std::vector<Entry>tmp;tmp.reserve(v.count);for(unsigned i=0;i<v.count;i++){auto it=src.find(so+i);tmp.push_back(it==src.end()?Entry{}:it->second);}auto&dst=heaps[dh.handle];for(unsigned i=0;i<v.count;i++){dst.erase(doo+i);if(tmp[i].res)dst[doo+i]=tmp[i];}}return false;
}
static void on_tables(command_list*c,shader_stage stage,pipeline_layout layout,uint32_t first,uint32_t n,const descriptor_table*t,uint32_t,const uint32_t*){
 if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&st=lists[c];for(unsigned i=0;i<n;i++){if(unsigned(stage)&unsigned(shader_stage::compute))st.compute_tables[first+i]={layout.handle,t[i]};if(unsigned(stage)&unsigned(shader_stage::all_graphics))st.graphics_tables[first+i]={layout.handle,t[i]};}}
static void on_push(command_list*c,shader_stage stage,pipeline_layout,uint32_t param,const descriptor_table_update&u){
 if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&st=lists[c];for(unsigned i=0;i<std::min(u.count,256u);i++){auto e=entry(u,i);uint64_t k=(uint64_t(param)<<32)|(u.binding+i);auto set=[&](auto&map){map.erase(k);if(e.res)map[k]=e;};if(unsigned(stage)&unsigned(shader_stage::compute))set(st.compute_push);if(unsigned(stage)&unsigned(shader_stage::all_graphics))set(st.graphics_push);}}
static void emit_binding(const Entry&e,unsigned param,unsigned slot,const char*kind){
 if(!capture_file||binding_lines>=100000||!e.res)return;
 auto t=textures.find(e.res);auto b=buffers.find(e.res);
 if(t!=textures.end()){auto&r=t->second;++binding_lines;fprintf(capture_file," BIND %s param=%u slot=%u type=%u res=%llx %ux%u depth_layers=%u levels=%u fmt=%u viewfmt=%u dim=%u\n",kind,param,slot,e.type,(unsigned long long)e.res,r.texture.width,r.texture.height,unsigned(r.texture.depth_or_layers),unsigned(r.texture.levels),unsigned(r.texture.format),e.fmt,unsigned(r.type));}
 else if(b!=buffers.end()){++binding_lines;fprintf(capture_file," BUFFER %s param=%u slot=%u type=%u res=%llx bytes=%llu offset=%llu range=%llu\n",kind,param,slot,e.type,(unsigned long long)e.res,(unsigned long long)b->second,(unsigned long long)e.offset,(unsigned long long)e.size);}
}
static void emit_bindings(command_list*c,State&st,bool compute){
 auto&tables=compute?st.compute_tables:st.graphics_tables;auto&push=compute?st.compute_push:st.graphics_push;
 for(auto&t:tables){auto li=layouts.find(t.second.layout);if(li==layouts.end())continue;for(auto&r:li->second){if(r.param!=t.first)continue;descriptor_heap heap={0};uint32_t offset=0;if(!location(c->get_device(),t.second.table,r.binding,heap,offset))continue;auto hi=heaps.find(heap.handle);if(hi==heaps.end())continue;for(unsigned j=0;j<r.count;j++){auto it=hi->second.find(offset+j);if(it!=hi->second.end()&&it->second.type==r.type)emit_binding(it->second,r.param,r.binding+j,"TABLE");}}}
 for(auto&p:push)emit_binding(p.second,unsigned(p.first>>32),unsigned(p.first),"PUSH");
 if(!compute){auto v=views.find(st.depth.handle);if(v!=views.end())emit_binding({v->second.handle,0,99,0,0},999,0,"DSV");}
}

static bool pass(command_list*c,bool compute,bool full){if(!dx(c->get_device()))return false;std::lock_guard<std::mutex>l(mx);auto i=lists.find(c);if(i==lists.end())return false;auto&s=i->second;uint64_t h=compute?s.cs:s.ps;if(!h)return false;
 if(capturing&&capture_file&&capture_count<12000&&(compute||full)){
 uint64_t key=h^(compute?0xabcdef1234567890ull:0);for(auto v:s.rt)key^=v.handle+0x9e3779b97f4a7c15ull+(key<<6)+(key>>2);
 if(capture_passes.insert(key).second){++capture_count;fprintf(capture_file,"PASS frame=%u stage=%s shader=%016llx rt_count=%zu\n",frame,compute?"CS":"PS",(unsigned long long)h,compute?size_t(0):s.rt.size());
 if(!compute)for(size_t slot=0;slot<s.rt.size();++slot){auto v=views.find(s.rt[slot].handle);if(v==views.end())continue;auto t=textures.find(v->second.handle);if(t==textures.end())continue;auto&r=t->second;fprintf(capture_file," RT %zu resource=%llx %ux%u fmt=%u\n",slot,(unsigned long long)v->second.handle,r.texture.width,r.texture.height,unsigned(r.texture.format));}
 emit_bindings(c,s,compute);
 if(capture_shaders.insert(h).second){auto b=bytecode.find(h);if(b!=bytecode.end()){wchar_t name[64];swprintf(name,64,L"%s_%016llx.cso",compute?L"CS":L"PS",(unsigned long long)h);FILE*f=_wfopen((capture_dir+L"\\"+name).c_str(),L"wb");if(f){fwrite(b->second.data(),1,b->second.size(),f);fclose(f);}else fprintf(capture_file," BYTECODE_WRITE_FAILED\n");}else fprintf(capture_file," BYTECODE_NOT_CACHED\n");}
 }}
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
 ImGui::TextUnformatted("Legion Enhanced v0.4 | DX12 Resource Probe");
 if(ImGui::Button("Capture atmosphere (Ctrl+F6)"))capture_requested=true;
 ImGui::Text("Capture: %s | passes %u | error %u",capturing?"recording":(capture_requested?"queued":"idle"),capture_count,capture_error);
 ImGui::TextDisabled("Output next to game executable; 8 frames; shader and binding metadata.");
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
static void present(effect_runtime*){std::lock_guard<std::mutex>l(mx);++frame;static bool prev_capture=false;bool capture_key=(GetAsyncKeyState(VK_CONTROL)&0x8000)&&(GetAsyncKeyState(VK_F6)&0x8000);if(capture_key&&!prev_capture)capture_requested=true;prev_capture=capture_key;if(capturing&&frame-capture_start>=8)finish_capture();if(capture_requested&&!capturing)begin_capture();if(armed){if(++armed_frames>=60){armed=false;armed_frames=0;if(logfile)fprintf(logfile,"AUTO_DISARM after 60 frames\n");}}else armed_frames=0;static bool prev1=false,prev2=false;bool k1=(GetAsyncKeyState(VK_F9)&0x8000)!=0,k2=(GetAsyncKeyState(VK_F10)&0x8000)!=0;if(k1&&!prev1){armed=false;mode=(mode+1)%6;if(logfile)fprintf(logfile,"SELECT %u %s (disarmed)\n",mode,names[mode]);}if(k2&&!prev2){armed=mode!=0&&!armed;if(logfile)fprintf(logfile,"ARM %u %s\n",unsigned(armed),names[mode]);}prev1=k1;prev2=k2;if(logfile&&frame%120==0){fprintf(logfile,"FRAME %u mode=%u armed=%u skipped=%u velocity=%zu trace=%u\n",frame,mode,unsigned(armed),skipped,velocity.size(),trace);fflush(logfile);}}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;wchar_t path[MAX_PATH];DWORD n=GetModuleFileNameW(m,path,MAX_PATH);if(n&&n<MAX_PATH){std::wstring p(path,n);p.resize(p.find_last_of(L'.'));logfile=_wfopen((p+L".log").c_str(),L"w");}if(logfile){fprintf(logfile,"Legion Enhanced v0.4 Resource Probe | Ctrl+F6 capture, F9 select, F10 toggle\n");fflush(logfile);}using reshade::addon_event;
reshade::register_event<addon_event::init_resource>(init_res);
reshade::register_event<addon_event::destroy_resource>(destroy_res);
reshade::register_event<addon_event::init_resource_view>(init_view);
reshade::register_event<addon_event::destroy_resource_view>(destroy_view);
reshade::register_event<addon_event::init_pipeline>(init_pipe);
reshade::register_event<addon_event::init_pipeline_layout>(on_layout);
reshade::register_event<addon_event::destroy_pipeline_layout>(destroy_layout);
reshade::register_event<addon_event::bind_descriptor_tables>(on_tables);
reshade::register_event<addon_event::push_descriptors>(on_push);
reshade::register_event<addon_event::update_descriptor_tables>(on_update);
reshade::register_event<addon_event::copy_descriptor_tables>(on_copy);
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
}else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("Legion Enhanced",overlay);reshade::unregister_addon(m);if(capture_file)fclose(capture_file);if(logfile)fclose(logfile);}return TRUE;}
