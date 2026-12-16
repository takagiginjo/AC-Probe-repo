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
#include <cmath>
#include <cstring>
using namespace reshade::api;
extern "C" __declspec(dllexport) const char *NAME="Legion Enhanced Graphics Lab";
extern "C" __declspec(dllexport) const char *DESCRIPTION="DX12 pass isolation and velocity resource diagnostics.";
static std::mutex mx;
static FILE *logfile=nullptr;
static unsigned frame=0,mode=0,skipped=0,trace=0;
static bool armed=false;
static bool preview=false;
static bool boundary_test=false;
static ULONGLONG boundary_until=0;
static unsigned boundary_hits=0,boundary_applied=0,boundary_blocked=0;
static void start_boundary(){armed=false;boundary_test=true;boundary_until=GetTickCount64()+5000;if(logfile){fprintf(logfile,"BOUNDARY START frame=%u\n",frame);fflush(logfile);}}
static unsigned hud_test=0,hud_test_until=0,hud_test_matches[3]={},hud_test_skips[3]={};
static ULONGLONG hud_test_deadline=0;
static void start_hud_test(unsigned id){armed=false;hud_test=id;hud_test_until=frame+180;hud_test_deadline=GetTickCount64()+5000;if(logfile){fprintf(logfile,"HUD_ISOLATE START candidate=%u frame=%u\n",id,frame);fflush(logfile);}}
static void stop_hud_test(){if(hud_test&&logfile){fprintf(logfile,"HUD_ISOLATE END candidate=%u frame=%u matches=%u skips=%u\n",hud_test,frame,hud_test_matches[hud_test],hud_test_skips[hud_test]);fflush(logfile);}hud_test=0;}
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
static bool hud_requested=false,hud_active=false;
static unsigned hud_start=0,hud_lines=0,hud_serial=0;
static FILE* hud_file=nullptr;
static std::string hud_status="Idle";
static std::unordered_set<uint64_t> hud_shaders;
static std::wstring hud_dir;
static uint64_t hud_seq=0;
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
static void begin_hud(){
 hud_requested=false;armed=false;hud_lines=0;hud_seq=0;hud_shaders.clear();
 wchar_t exe[32768]={};DWORD n=GetModuleFileNameW(nullptr,exe,32768);std::wstring path;
 if(n&&n<32768){path.assign(exe,n);auto pos=path.find_last_of(L"\\/");if(pos!=std::wstring::npos)path.resize(pos+1);else path.clear();}
 wchar_t name[100];swprintf(name,100,L"Legion-HUD-%llu-%u",(unsigned long long)GetTickCount64(),++hud_serial);hud_dir=path+name;
 if(!CreateDirectoryW(hud_dir.c_str(),nullptr)){hud_status="Directory creation failed";return;}
 hud_file=_wfopen((hud_dir+L"\\timeline.txt").c_str(),L"w");if(!hud_file){hud_status="File open failed";return;}
 hud_active=true;hud_start=frame;hud_status="Recording three frames";
 fprintf(hud_file,"HUD boundary trace: recording order, not GPU execution order. SUBMIT records identify command lists. No modification.\n");
}
static void end_hud(){if(hud_file){fprintf(hud_file,"END lines=%u shaders=%zu\n",hud_lines,hud_shaders.size());fclose(hud_file);hud_file=nullptr;}hud_active=false;hud_status="Saved HUD timeline";}
static void finish_capture(){if(capture_file){fprintf(capture_file,"END passes=%u shaders=%zu\n",capture_count,capture_shaders.size());fclose(capture_file);capture_file=nullptr;}capturing=false;if(logfile){fprintf(logfile,"CAPTURE END passes=%u shaders=%zu\n",capture_count,capture_shaders.size());fflush(logfile);}}
struct Range{unsigned param,binding,count,type;};
struct Table{uint64_t layout=0;descriptor_table table={0};};
struct Entry{uint64_t res=0;unsigned fmt=0,type=0;uint64_t offset=0,size=0;};
struct State{bool in_render_pass=false;uint64_t ps=0,cs=0;uint64_t pipeline_handle=0;std::vector<resource_view> rt;resource_view depth={0};std::unordered_map<unsigned,Table> graphics_tables,compute_tables;std::unordered_map<uint64_t,Entry> graphics_push,compute_push;};
static std::unordered_map<uint64_t,std::vector<Range>> layouts;
static std::unordered_map<uint64_t,std::unordered_map<uint32_t,Entry>> heaps;
static std::unordered_map<uint64_t,unsigned> view_formats;
static std::unordered_map<uint64_t,resource_view> motion_srvs;
static std::string live_status="Effect not bound";
static std::unordered_map<uint64_t,uint64_t> buffers;
static bool location(device*d,descriptor_table t,unsigned binding,descriptor_heap&heap,uint32_t&offset){if(!t.handle)return false;d->get_descriptor_heap_offset(t,binding,0,&heap,&offset);return heap.handle!=0;}
static std::unordered_map<uint64_t,Pipe> pipes;
static std::unordered_map<command_list*,State> lists;
static std::unordered_map<uint64_t,resource_desc> textures;
static std::unordered_map<uint64_t,resource> views;
static std::unordered_set<uint64_t> velocity,seen;
struct MotionState{resource_usage state=resource_usage::undefined;command_queue* queue=nullptr;unsigned submitted=0;};
static std::unordered_map<command_list*,std::unordered_map<uint64_t,resource_usage>> recorded_barriers;
static std::unordered_map<uint64_t,MotionState> submitted_states;
static std::unordered_map<uint64_t,unsigned> motion_seen,motion_format;
static bool dump_requested=false;
static unsigned dump_serial=0;
static std::string dump_status="Idle";
static thread_local bool own_copy=false;
static bool dx(device*d){return d->get_api()==device_api::d3d12;}
static uint64_t hash(const void*p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static void init_res(device*d,const resource_desc&r,const subresource_data*,resource_usage,resource h){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);if(r.type==resource_type::buffer){buffers[h.handle]=r.buffer.size;return;}if(r.type==resource_type::texture_1d||r.type==resource_type::texture_2d||r.type==resource_type::texture_3d)textures[h.handle]=r;}
static void destroy_res(device*d,resource r){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);textures.erase(r.handle);buffers.erase(r.handle);velocity.erase(r.handle);usage.erase(r.handle);submitted_states.erase(r.handle);motion_seen.erase(r.handle);motion_format.erase(r.handle);motion_srvs.erase(r.handle);if(velocity_resource.handle==r.handle){velocity_srv={0};velocity_resource={0};}}
static void init_view(device*d,resource r,resource_usage kind,const resource_view_desc&desc,resource_view h){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);views.erase(h.handle);view_formats.erase(h.handle);if(textures.count(r.handle)||buffers.count(r.handle)){views[h.handle]=r;view_formats[h.handle]=unsigned(desc.format);if(kind==resource_usage::shader_resource&&desc.format==format::r16g16_float)motion_srvs[r.handle]=h;}}
static void destroy_view(device*d,resource_view v){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);auto i=views.find(v.handle);if(i!=views.end()){auto m=motion_srvs.find(i->second.handle);if(m!=motion_srvs.end()&&m->second.handle==v.handle)motion_srvs.erase(m);}views.erase(v.handle);view_formats.erase(v.handle);}
static void init_pipe(device*d,pipeline_layout,uint32_t n,const pipeline_subobject*s,pipeline p){if(!dx(d))return;Pipe q{};for(unsigned i=0;i<n;i++){if(!s[i].data||!s[i].count)continue;bool ps=s[i].type==pipeline_subobject_type::pixel_shader,cs=s[i].type==pipeline_subobject_type::compute_shader;if(!ps&&!cs)continue;auto&a=*(const shader_desc*)s[i].data;if(!a.code||!a.code_size)continue;auto h=hash(a.code,a.code_size);{std::lock_guard<std::mutex>l(mx);if(!bytecode.count(h)&&a.code_size<=4*1024*1024&&cached_bytes+a.code_size<=256*1024*1024){auto b=(const unsigned char*)a.code;bytecode[h].assign(b,b+a.code_size);cached_bytes+=a.code_size;}}if(ps)q.ps=h;else q.cs=h;}std::lock_guard<std::mutex>l(mx);pipes[p.handle]=q;}
static void destroy_pipe(device*d,pipeline p){if(!dx(d))return;std::lock_guard<std::mutex>l(mx);pipes.erase(p.handle);}
static void bind(command_list*c,pipeline_stage stage,pipeline p){if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);auto&s=lists[c];auto i=pipes.find(p.handle);Pipe q=i==pipes.end()?Pipe{}:i->second;if(unsigned(stage)&unsigned(pipeline_stage::pixel_shader)){s.ps=q.ps;s.pipeline_handle=p.handle;}if(unsigned(stage)&unsigned(pipeline_stage::compute_shader))s.cs=q.cs;}
static void reset(command_list*c){std::lock_guard<std::mutex>l(mx);lists.erase(c);recorded_barriers.erase(c);}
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

static bool hud_output(resource r){auto t=textures.find(r.handle);if(t==textures.end())return false;auto &x=t->second;return x.type==resource_type::texture_2d&&x.texture.width>=640&&x.texture.height>=360&&x.texture.width>x.texture.height;}
static void hud_trace(command_list*c,const char*kind,uint32_t count,uint32_t instances,bool compute){
 if(!hud_active||!hud_file||hud_lines>=60000)return;
 auto it=lists.find(c);if(it==lists.end())return;auto&s=it->second;uint64_t h=compute?s.cs:s.ps;
 if(!compute){bool relevant=false;for(auto v:s.rt){auto i=views.find(v.handle);if(i!=views.end()&&hud_output(i->second))relevant=true;}if(!relevant)return;}
 ++hud_lines;fprintf(hud_file,"DRAW seq=%llu frame=%u list=%p kind=%s count=%u instances=%u shader=%016llx pipe=%llx rt=%zu depth=%llx\n",(unsigned long long)++hud_seq,frame,(void*)c,kind,count,instances,(unsigned long long)h,(unsigned long long)s.pipeline_handle,s.rt.size(),(unsigned long long)s.depth.handle);
 if(!compute)for(auto v:s.rt){auto i=views.find(v.handle);if(i==views.end())continue;auto t=textures.find(i->second.handle);if(t==textures.end())continue;auto&r=t->second;fprintf(hud_file," RT res=%llx %ux%u fmt=%u\n",(unsigned long long)i->second.handle,r.texture.width,r.texture.height,unsigned(r.texture.format));}
 if(h&&hud_shaders.size()<512&&hud_shaders.insert(h).second){auto b=bytecode.find(h);if(b!=bytecode.end()){wchar_t name[64];swprintf(name,64,L"%ls_%016llx.cso",compute?L"CS":L"PS",(unsigned long long)h);FILE*f=_wfopen((hud_dir+L"\\"+name).c_str(),L"wb");if(f){fwrite(b->second.data(),1,b->second.size(),f);fclose(f);}}}
}
static bool hud_indirect(command_list*c,indirect_command type,resource,uint64_t,uint32_t count,uint32_t stride){if(!dx(c->get_device()))return false;std::lock_guard<std::mutex>l(mx);hud_trace(c,"INDIRECT",count,stride,type==indirect_command::dispatch);return false;}
static bool hud_copy(command_list*c,resource src,resource dst){if(!dx(c->get_device())||own_copy)return false;std::lock_guard<std::mutex>l(mx);if(hud_active&&hud_file&&hud_lines<60000&&(hud_output(src)||hud_output(dst))){++hud_lines;fprintf(hud_file,"COPY seq=%llu frame=%u list=%p src=%llx dst=%llx\n",(unsigned long long)++hud_seq,frame,(void*)c,(unsigned long long)src.handle,(unsigned long long)dst.handle);}return false;}
static bool hud_copy_region(command_list*c,resource src,uint32_t,const subresource_box*,resource dst,uint32_t,const subresource_box*,filter_mode){return hud_copy(c,src,dst);}
static bool pass(command_list*c,bool compute,bool full){if(!dx(c->get_device()))return false;std::lock_guard<std::mutex>l(mx);auto i=lists.find(c);if(i==lists.end())return false;auto&s=i->second;uint64_t h=compute?s.cs:s.ps;if(!h)return false;
 if(capturing&&capture_file&&capture_count<12000&&(compute||full)){
 uint64_t key=h^(compute?0xabcdef1234567890ull:0);for(auto v:s.rt)key^=v.handle+0x9e3779b97f4a7c15ull+(key<<6)+(key>>2);
 if(capture_passes.insert(key).second){++capture_count;fprintf(capture_file,"PASS frame=%u stage=%s shader=%016llx rt_count=%zu\n",frame,compute?"CS":"PS",(unsigned long long)h,compute?size_t(0):s.rt.size());
 if(!compute)for(size_t slot=0;slot<s.rt.size();++slot){auto v=views.find(s.rt[slot].handle);if(v==views.end())continue;auto t=textures.find(v->second.handle);if(t==textures.end())continue;auto&r=t->second;fprintf(capture_file," RT %zu resource=%llx %ux%u fmt=%u\n",slot,(unsigned long long)v->second.handle,r.texture.width,r.texture.height,unsigned(r.texture.format));}
 emit_bindings(c,s,compute);
 if(capture_shaders.insert(h).second){auto b=bytecode.find(h);if(b!=bytecode.end()){wchar_t name[64];swprintf(name,64,L"%s_%016llx.cso",compute?L"CS":L"PS",(unsigned long long)h);FILE*f=_wfopen((capture_dir+L"\\"+name).c_str(),L"wb");if(f){fwrite(b->second.data(),1,b->second.size(),f);fclose(f);}else fprintf(capture_file," BYTECODE_WRITE_FAILED\n");}else fprintf(capture_file," BYTECODE_NOT_CACHED\n");}
 }}
 if(!compute&&s.rt.size()>=5){auto v=views.find(s.rt[4].handle);if(v!=views.end()){auto t=textures.find(v->second.handle);if(t!=textures.end()){auto &r=t->second;if(r.texture.format==format::r16g16_typeless||r.texture.format==format::r16g16_float){last_velocity_frame=frame;motion_seen[v->second.handle]=frame;auto vf=view_formats.find(s.rt[4].handle);if(vf!=view_formats.end())motion_format[v->second.handle]=vf->second;if(velocity.insert(v->second.handle).second&&logfile)fprintf(logfile,"VELOCITY frame=%u res=%llx %ux%u shader=%016llx\n",frame,(unsigned long long)v->second.handle,r.texture.width,r.texture.height,(unsigned long long)h);}}}}
 if(full&&!compute&&trace<3000&&logfile){for(auto r:s.rt){auto v=views.find(r.handle);if(v==views.end())continue;auto t=textures.find(v->second.handle);if(t==textures.end())continue;auto key=h^(v->second.handle*0x9e3779b97f4a7c15ull);if(seen.insert(key).second){++trace;fprintf(logfile,"FULLSCREEN frame=%u shader=%016llx res=%llx %ux%u fmt=%u\n",frame,(unsigned long long)h,(unsigned long long)v->second.handle,t->second.texture.width,t->second.texture.height,unsigned(t->second.texture.format));}}}
 // Explicit opt-in, only exact known shader hashes, only direct fullscreen draws or dispatches.
 for(unsigned k=1;k<6;k++)if(h==targets[k]&&(compute||full))++matches[k];
 if(!hud_active&&!hud_test&&armed&&mode>0&&h==targets[mode]&&(compute||full)){++skipped;return true;}return false;
}
static bool isolate_hud(command_list*c,bool indexed_draw,uint32_t n,uint32_t inst){
 if(own_copy||inst!=1)return false;
 auto it=lists.find(c);if(it==lists.end())return false;auto&s=it->second;
 unsigned id=0;
 if(!indexed_draw&&n==4&&s.ps==0x21a3a0d9f4563834ull)id=1;
 if(indexed_draw&&s.ps==0x9ee9db43c534ff61ull)id=2;
 if(!id||s.rt.size()!=1||s.depth.handle)return false;
 auto v=views.find(s.rt[0].handle);if(v==views.end())return false;
 auto t=textures.find(v->second.handle);if(t==textures.end())return false;auto&r=t->second;
 if(r.type!=resource_type::texture_2d||r.texture.width!=1920||r.texture.height!=1080)return false;
 ++hud_test_matches[id];
 if(hud_test&& (frame>=hud_test_until||GetTickCount64()>=hud_test_deadline))stop_hud_test();
 if(hud_test!=id||hud_active||capturing)return false;
 ++hud_test_skips[id];
 if(hud_test_skips[id]<=10&&logfile){fprintf(logfile,"HUD_ISOLATE SKIP candidate=%u frame=%u shader=%016llx count=%u target=%llx\n",id,frame,(unsigned long long)s.ps,n,(unsigned long long)v->second.handle);fflush(logfile);}
 return true;
}
static bool boundary_begin(command_list*c,uint32_t,const render_pass_render_target_desc*,const render_pass_depth_stencil_desc*,render_pass_flags){if(dx(c->get_device())&&!own_copy){std::lock_guard<std::mutex>l(mx);lists[c].in_render_pass=true;}return false;}
static bool boundary_end(command_list*c){if(dx(c->get_device())&&!own_copy){std::lock_guard<std::mutex>l(mx);lists[c].in_render_pass=false;}return false;}
static resource_view boundary_target(command_list*c,uint32_t n,uint32_t inst){
 if(!boundary_test||GetTickCount64()>=boundary_until||hud_test||hud_active||capturing||n!=4||inst!=1)return {0};
 auto i=lists.find(c);if(i==lists.end())return {0};auto&s=i->second;
 if(s.ps!=0x21a3a0d9f4563834ull||s.rt.size()!=1||s.depth.handle)return {0};
 auto v=views.find(s.rt[0].handle);if(v==views.end())return {0};auto t=textures.find(v->second.handle);if(t==textures.end())return {0};
 auto&r=t->second;if(r.type!=resource_type::texture_2d||r.texture.width!=1920||r.texture.height!=1080||r.texture.samples!=1)return {0};
 ++boundary_hits;if(s.in_render_pass){++boundary_blocked;return {0};}
 ++boundary_applied;if(logfile&&boundary_applied<=12){fprintf(logfile,"BOUNDARY APPLY frame=%u target=%llx\n",frame,(unsigned long long)v->second.handle);fflush(logfile);}return s.rt[0];
}
static bool draw(command_list*c,uint32_t n,uint32_t inst,uint32_t first,uint32_t first_instance){if(own_copy)return false;resource_view target={0};if(dx(c->get_device())){std::lock_guard<std::mutex>l(mx);target=boundary_target(c,n,inst);}if(target.handle){own_copy=true;c->draw(n,inst,first,first_instance);const float gray[]={0.18f,0.18f,0.18f,1.f};c->clear_render_target_view(target,gray);own_copy=false;return true;}if(dx(c->get_device())){std::lock_guard<std::mutex>l(mx);hud_trace(c,"DRAW",n,inst,false);if(isolate_hud(c,false,n,inst))return true;}return pass(c,false,inst==1&&(n==3||n==4||n==6));}
static bool indexed(command_list*c,uint32_t n,uint32_t inst,uint32_t,int32_t,uint32_t){if(dx(c->get_device())){std::lock_guard<std::mutex>l(mx);hud_trace(c,"INDEXED",n,inst,false);if(isolate_hud(c,true,n,inst))return true;}return pass(c,false,inst==1&&n==6);}
static bool dispatch(command_list*c,uint32_t x,uint32_t y,uint32_t z){if(dx(c->get_device())){std::lock_guard<std::mutex>l(mx);hud_trace(c,"DISPATCH",x,y,true);}return pass(c,true,true);}
static void barrier(command_list*c,uint32_t n,const resource*r,const resource_usage*old,const resource_usage*next){if(!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);if(own_copy||!old||!next)return;for(unsigned i=0;i<n;i++){if(!velocity.count(r[i].handle))continue;recorded_barriers[c][r[i].handle]=next[i];usage[r[i].handle]=next[i];if(!logfile||trace>=3000)continue;uint64_t k=r[i].handle^(uint64_t(unsigned(old[i]))<<32)^uint64_t(unsigned(next[i]));if(seen.insert(k).second){++trace;fprintf(logfile,"VELOCITY_BARRIER frame=%u res=%llx old=%x new=%x\n",frame,(unsigned long long)r[i].handle,unsigned(old[i]),unsigned(next[i]));}}}

static void executed(command_queue*q,command_list*c){
 if(own_copy||!dx(c->get_device()))return;std::lock_guard<std::mutex>l(mx);
 if(hud_active&&hud_file&&hud_lines<60000){++hud_lines;fprintf(hud_file,"SUBMIT seq=%llu frame=%u queue=%p list=%p\n",(unsigned long long)++hud_seq,frame,(void*)q,(void*)c);}
 auto it=recorded_barriers.find(c);if(it==recorded_barriers.end())return;
 for(auto&p:it->second)if(velocity.count(p.first))submitted_states[p.first]={p.second,q,frame};
}
static float half_float(uint16_t h){unsigned exp=(h>>10)&31,m=h&1023;float x=exp==0?std::ldexp(float(m),-24):exp==31?0.f:std::ldexp(float(1024+m),int(exp)-25);return h&32768?-x:x;}
static void dump_velocity(effect_runtime*rt){
 auto*q=rt->get_command_queue();if(!q)return;auto*d=q->get_device();if(!dx(d))return;
 resource src={0};resource_usage state=resource_usage::undefined;unsigned width=0,height=0,fmt=0,viewfmt=0,serial=0;
 {
 std::lock_guard<std::mutex>l(mx);if(!dump_requested)return;dump_requested=false;armed=false;dump_status="Selecting fresh velocity candidate";
 uint64_t best=0;for(auto h:velocity){auto t=textures.find(h);auto a=submitted_states.find(h);auto m=motion_seen.find(h);
 if(t==textures.end()||a==submitted_states.end()||m==motion_seen.end()||a->second.queue!=q||frame-m->second>2||frame-a->second.submitted>2)continue;
 auto&r=t->second;auto st=a->second.state;
 if(r.type!=resource_type::texture_2d||r.texture.samples!=1||r.texture.depth_or_layers!=1||r.texture.levels!=1||r.texture.width<640||r.texture.width>4096||r.texture.height<360||r.texture.width<=r.texture.height||r.texture.height>2160)continue;
 if(st!=resource_usage::shader_resource&&st!=resource_usage::shader_resource_pixel&&st!=resource_usage::shader_resource_non_pixel&&st!=resource_usage::copy_source)continue;
 if(r.texture.format!=format::r16g16_typeless&&r.texture.format!=format::r16g16_float)continue;
 uint64_t area=uint64_t(r.texture.width)*r.texture.height;if(area<=best)continue;best=area;src={h};state=st;width=r.texture.width;height=r.texture.height;fmt=unsigned(r.texture.format);auto v=motion_format.find(h);viewfmt=v==motion_format.end()?0:v->second;
 }
 if(!src.handle){dump_status="Skipped: no fresh same-queue shader-readable scene velocity";if(logfile){fprintf(logfile,"VELOCITY DUMP SKIPPED frame=%u\n",frame);fflush(logfile);}return;}serial=++dump_serial;dump_status="Reading velocity (one-time GPU stall)";
 }
 auto status=[](const char*t){std::lock_guard<std::mutex>l(mx);dump_status=t;if(logfile){fprintf(logfile,"VELOCITY DUMP %s\n",t);fflush(logfile);}};
 auto*c=q->get_immediate_command_list();if(!c){status("No graphics immediate list");return;}
 const unsigned pitch=(width*4+255)&~255u;const uint64_t bytes=uint64_t(pitch)*height;resource dst={0};
 own_copy=true;
 if(!d->create_resource(resource_desc(bytes,memory_heap::readback,resource_usage::copy_dest),nullptr,resource_usage::copy_dest,&dst)){own_copy=false;status("Readback allocation failed");return;}
 if(state!=resource_usage::copy_source){auto copy=resource_usage::copy_source;c->barrier(1,&src,&state,&copy);}
 c->copy_texture_to_buffer(src,0,nullptr,dst,0,pitch/4,height);
 if(state!=resource_usage::copy_source){auto copy=resource_usage::copy_source;c->barrier(1,&src,&copy,&state);}
 q->flush_immediate_command_list();q->wait_idle();
 void*ptr=nullptr;bool mapped=d->map_buffer_region(dst,0,bytes,map_access::read_only,&ptr);
 if(!mapped||!ptr){d->destroy_resource(dst);own_copy=false;status("Readback map failed");return;}
 wchar_t exe[32768]={};DWORD n=GetModuleFileNameW(nullptr,exe,32768);std::wstring path;if(n&&n<32768){path.assign(exe,n);auto pos=path.find_last_of(L"\\/");if(pos!=std::wstring::npos)path.resize(pos+1);else path.clear();}
 wchar_t name[100];swprintf(name,100,L"Legion-Velocity-%llu-%u",(unsigned long long)GetTickCount64(),serial);path+=name;CreateDirectoryW(path.c_str(),nullptr);
 FILE*raw=_wfopen((path+L"\\velocity.rg16").c_str(),L"wb");
 FILE*meta=_wfopen((path+L"\\info.txt").c_str(),L"w");
 FILE*img=_wfopen((path+L"\\velocity-preview.ppm").c_str(),L"wb");
 if(meta){fprintf(meta,"width=%u height=%u resource_format=%u RTV_format=%u raw_row_bytes=%u source=%llx state=%x\nPreview assumes half floats unless RTV format is UNORM or SNORM; encoding unverified. Red/green signed velocity, blue magnitude, gain 8.\n",width,height,fmt,viewfmt,width*4,(unsigned long long)src.handle,unsigned(state));fclose(meta);}
 if(img)fprintf(img,"P6\n%u %u\n255\n",width,height);
 auto*data=static_cast<const unsigned char*>(ptr);
 auto decode=[&](uint16_t v){if(viewfmt==35)return float(v)/65535.f*2.f-1.f;if(viewfmt==37)return (std::max)(-1.f,float(int16_t(v))/32767.f);return half_float(v);};
 auto byte=[](float v){return (unsigned char)((std::max)(0.f,(std::min)(255.f,v)));};
 for(unsigned y=0;y<height;y++){auto*row=data+uint64_t(y)*pitch;if(raw)fwrite(row,1,width*4,raw);if(img)for(unsigned x=0;x<width;x++){uint16_t v[2];memcpy(v,row+x*4,4);float a=decode(v[0]),b=decode(v[1]);unsigned char rgb[]={byte(128+1024*a),byte(128+1024*b),byte(2048*std::sqrt(a*a+b*b))};fwrite(rgb,1,3,img);}}
 if(raw)fclose(raw);if(img)fclose(img);
 d->unmap_buffer_region(dst);d->destroy_resource(dst);own_copy=false;status(raw&&img&&meta?"Saved velocity raw + PPM preview":"Output incomplete: file open failed");
}


static void live_effect(effect_runtime*rt,command_list*,resource_view,resource_view){
 auto*q=rt->get_command_queue();if(!q||!dx(q->get_device()))return;
 auto u=rt->find_uniform_variable("LegionGraphics.fx","VelocityReady");
 if(!u.handle)return;
 resource_view srv={0};uint64_t best=0;
 {std::lock_guard<std::mutex>l(mx);
 for(auto h:velocity){auto t=textures.find(h);auto a=submitted_states.find(h);auto m=motion_seen.find(h);auto v=motion_srvs.find(h);
 if(t==textures.end()||a==submitted_states.end()||m==motion_seen.end()||v==motion_srvs.end())continue;
 if(a->second.queue!=q||a->second.state!=resource_usage::shader_resource||frame-m->second>2||frame-a->second.submitted>2)continue;
 auto&r=t->second;if(r.type!=resource_type::texture_2d||r.texture.width<640||r.texture.height<360||r.texture.width<=r.texture.height||r.texture.samples!=1||r.texture.depth_or_layers!=1||r.texture.levels!=1)continue;
 auto area=uint64_t(r.texture.width)*r.texture.height;if(area>best){best=area;srv=v->second;}}
 live_status=srv.handle?"Native RG16 float SRV bound":"No safe full shader-readable velocity SRV; MB disabled";
 }
 bool ready=srv.handle!=0;rt->update_texture_bindings("LEGION_VELOCITY",srv,srv);rt->set_uniform_value_bool(u,&ready,1);
}

static void overlay(effect_runtime*){
 std::lock_guard<std::mutex>l(mx);
 ImGui::TextUnformatted("Legion Enhanced v0.9 | Scene Boundary Test");
 if(ImGui::Button("Gray scene marker (Ctrl+F12)")){stop_hud_test();start_boundary();}
 if(ImGui::Button("Stop scene marker"))boundary_test=false;
 ImGui::Text("Boundary: %s | matches %u | applied %u | render-pass blocked %u",boundary_test?"active":"off",boundary_hits,boundary_applied,boundary_blocked);
 if(ImGui::Button("Capture HUD boundary (Ctrl+F8)"))hud_requested=true;
 ImGui::Text("HUD trace: %s | events %u",hud_status.c_str(),hud_lines);
 ImGui::Separator();
 ImGui::TextUnformatted("HUD isolation: 1080p, direct draws only");
 if(ImGui::Button("Test A: scene composition (Ctrl+F9)"))start_hud_test(1);
 if(ImGui::Button("Test B: indexed overlay (Ctrl+F10)"))start_hud_test(2);
 if(ImGui::Button("Stop isolation (Ctrl+F11)"))stop_hud_test();
 ImGui::Text("Active test: %u (expires after 180 frames or 5 seconds)",hud_test);
 ImGui::Text("A matches %u / skipped %u",hud_test_matches[1],hud_test_skips[1]);
 ImGui::Text("B matches %u / skipped %u",hud_test_matches[2],hud_test_skips[2]);
 ImGui::TextWrapped("%s",live_status.c_str());
 ImGui::TextDisabled("Remove or disable old LegionGraphics.fx. No final-frame effects in this build.");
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
 if(ImGui::Button("Dump velocity (Ctrl+F7)"))dump_requested=true;
 ImGui::TextWrapped("%s",dump_status.c_str());
 ImGui::TextDisabled("One-shot readback; may briefly stall. No blur applied.");
 ImGui::TextWrapped("Shader suppression can corrupt rendering. Disable before continuing gameplay.");
}
static void present(effect_runtime*runtime){ {std::lock_guard<std::mutex>l(mx);static bool prev_dump=false;bool key=(GetAsyncKeyState(VK_CONTROL)&0x8000)&&(GetAsyncKeyState(VK_F7)&0x8000);if(key&&!prev_dump)dump_requested=true;prev_dump=key;}dump_velocity(runtime);std::lock_guard<std::mutex>l(mx);++frame;
 if(boundary_test&&GetTickCount64()>=boundary_until){boundary_test=false;if(logfile){fprintf(logfile,"BOUNDARY END matches=%u applied=%u blocked=%u\n",boundary_hits,boundary_applied,boundary_blocked);fflush(logfile);}}
 static bool prev_boundary=false;bool bk=(GetAsyncKeyState(VK_CONTROL)&0x8000)&&(GetAsyncKeyState(VK_F12)&0x8000);
 if(bk&&!prev_boundary){if(boundary_test)boundary_test=false;else{stop_hud_test();start_boundary();}}prev_boundary=bk;
 if(hud_test&&(frame>=hud_test_until||GetTickCount64()>=hud_test_deadline))stop_hud_test();
 static bool pa=false,pb=false,pc=false;
 bool ctrl=(GetAsyncKeyState(VK_CONTROL)&0x8000)!=0;
 bool a=ctrl&&(GetAsyncKeyState(VK_F9)&0x8000),b=ctrl&&(GetAsyncKeyState(VK_F10)&0x8000),cc=ctrl&&(GetAsyncKeyState(VK_F11)&0x8000);
 if(a&&!pa){boundary_test=false;start_hud_test(1);}if(b&&!pb){boundary_test=false;start_hud_test(2);}if(cc&&!pc)stop_hud_test();pa=a;pb=b;pc=cc;
 static bool prev_hud=false;bool hk=(GetAsyncKeyState(VK_CONTROL)&0x8000)&&(GetAsyncKeyState(VK_F8)&0x8000);if(hk&&!prev_hud)hud_requested=true;prev_hud=hk;if(hud_active&&frame-hud_start>=3)end_hud();if(hud_requested&&!hud_active)begin_hud();if(hud_active){armed=false;stop_hud_test();}static bool prev_capture=false;bool capture_key=(GetAsyncKeyState(VK_CONTROL)&0x8000)&&(GetAsyncKeyState(VK_F6)&0x8000);if(capture_key&&!prev_capture)capture_requested=true;prev_capture=capture_key;if(capturing&&frame-capture_start>=8)finish_capture();if(capture_requested&&!capturing){stop_hud_test();begin_capture();}if(armed){if(++armed_frames>=60){armed=false;armed_frames=0;if(logfile)fprintf(logfile,"AUTO_DISARM after 60 frames\n");}}else armed_frames=0;static bool prev1=false,prev2=false;bool k1=!ctrl&&(GetAsyncKeyState(VK_F9)&0x8000)!=0,k2=!ctrl&&(GetAsyncKeyState(VK_F10)&0x8000)!=0;if(k1&&!prev1){armed=false;mode=(mode+1)%6;if(logfile)fprintf(logfile,"SELECT %u %s (disarmed)\n",mode,names[mode]);}if(k2&&!prev2){armed=mode!=0&&!armed;if(logfile)fprintf(logfile,"ARM %u %s\n",unsigned(armed),names[mode]);}prev1=k1;prev2=k2;if(logfile&&frame%120==0){fprintf(logfile,"FRAME %u mode=%u armed=%u skipped=%u velocity=%zu trace=%u\n",frame,mode,unsigned(armed),skipped,velocity.size(),trace);fflush(logfile);}}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;wchar_t path[MAX_PATH];DWORD n=GetModuleFileNameW(m,path,MAX_PATH);if(n&&n<MAX_PATH){std::wstring p(path,n);p.resize(p.find_last_of(L'.'));logfile=_wfopen((p+L".log").c_str(),L"w");}if(logfile){fprintf(logfile,"Legion Enhanced v0.9 Scene Boundary Test | Ctrl+F6 capture, F9 select, F10 toggle\n");fflush(logfile);}using reshade::addon_event;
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
reshade::register_event<addon_event::begin_render_pass>(boundary_begin);
reshade::register_event<addon_event::end_render_pass>(boundary_end);
reshade::register_event<addon_event::draw>(draw);
reshade::register_event<addon_event::draw_indexed>(indexed);
reshade::register_event<addon_event::dispatch>(dispatch);
reshade::register_event<addon_event::barrier>(barrier);
reshade::register_event<addon_event::execute_command_list>(executed);
reshade::register_event<addon_event::reshade_present>(present);
reshade::register_event<addon_event::draw_or_dispatch_indirect>(hud_indirect);
reshade::register_event<addon_event::copy_resource>(hud_copy);
reshade::register_event<addon_event::copy_texture_region>(hud_copy_region);
reshade::register_overlay("Legion Enhanced",overlay);
}else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("Legion Enhanced",overlay);reshade::unregister_addon(m);if(hud_file)fclose(hud_file);if(capture_file)fclose(capture_file);if(logfile)fclose(logfile);}return TRUE;}
