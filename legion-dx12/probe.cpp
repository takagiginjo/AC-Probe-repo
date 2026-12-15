#include <windows.h>
#include <reshade.hpp>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>
#include <algorithm>
using namespace reshade::api;
extern "C" __declspec(dllexport) const char *NAME="Legion DX12 Probe";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Read-only DX12 resource and pipeline survey.";
static std::mutex mx;
static FILE *logfile=nullptr;
static std::wstring dir;
static unsigned frame=0, lines=0, dumps=0, copies=0, resource_lines=0, view_lines=0, pipeline_lines=0;
struct Tex {unsigned w,h,f;};
struct View {uint64_t res; unsigned fmt;};
struct State {uint64_t pipe=0;};
static std::unordered_map<uint64_t,Tex> textures;
static std::unordered_map<uint64_t,View> views;
static std::unordered_map<command_list*,State> states;
static std::unordered_set<uint64_t> seen, dumped;
static uint64_t hash(const void *p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static bool dx(device *d){return d->get_api()==device_api::d3d12;}
static bool active(){return logfile&&frame<12000;}
static void on_resource(device*d,const resource_desc&r,const subresource_data*,resource_usage,resource h){
 if(!dx(d)||r.type!=resource_type::texture_2d||r.texture.width<640||r.texture.height<360||r.texture.samples!=1)return;
 std::lock_guard<std::mutex> l(mx);if(!active())return;
 textures[h.handle]={r.texture.width,r.texture.height,(unsigned)r.texture.format};
 if(resource_lines++<12000)fprintf(logfile,"RESOURCE %llx %ux%u fmt=%u usage=%x\n",(unsigned long long)h.handle,r.texture.width,r.texture.height,(unsigned)r.texture.format,(unsigned)r.usage);
}
static void on_destroy_resource(device*d,resource r){if(!dx(d))return;std::lock_guard<std::mutex> l(mx);textures.erase(r.handle);}
static void on_view(device*d,resource r,resource_usage usage,const resource_view_desc&v,resource_view h){
 if(!dx(d))return;std::lock_guard<std::mutex> l(mx);if(!active())return;
 views.erase(h.handle);if(!textures.count(r.handle))return;
 views[h.handle]={r.handle,(unsigned)v.format};
 if(view_lines++<16000)fprintf(logfile,"VIEW %llx resource=%llx fmt=%u usage=%x\n",(unsigned long long)h.handle,(unsigned long long)r.handle,(unsigned)v.format,(unsigned)usage);
}
static void on_destroy_view(device*d,resource_view v){if(!dx(d))return;std::lock_guard<std::mutex> l(mx);views.erase(v.handle);}
static void on_pipeline(device*d,pipeline_layout layout,uint32_t n,const pipeline_subobject *sub,pipeline p){
 if(!dx(d))return;std::lock_guard<std::mutex> l(mx);if(!active())return;
 for(uint32_t i=0;i<n;i++){
  bool cs=sub[i].type==pipeline_subobject_type::compute_shader, ps=sub[i].type==pipeline_subobject_type::pixel_shader;
  if(!cs&&!ps)continue;
  auto *a=(const shader_desc*)sub[i].data;if(!a)continue;
  for(uint32_t k=0;k<sub[i].count;k++){
   if(!a[k].code||!a[k].code_size||a[k].code_size>4*1024*1024)continue;
   auto h=hash(a[k].code,a[k].code_size);
   if(pipeline_lines++<12000)fprintf(logfile,"PIPE %llx layout=%llx %s hash=%016llx bytes=%zu\n",(unsigned long long)p.handle,(unsigned long long)layout.handle,cs?"CS":"PS",(unsigned long long)h,a[k].code_size);
   if(dumps<2048&&dumped.insert(h).second){wchar_t name[96];swprintf(name,96,L"\\%ls_%016llx.cso",cs?L"CS":L"PS",(unsigned long long)h);FILE*f=_wfopen((dir+name).c_str(),L"wb");if(f){size_t wrote=fwrite(a[k].code,1,a[k].code_size,f);fclose(f);if(wrote==a[k].code_size)++dumps;else fprintf(logfile,"DUMP_WRITE_FAILED %016llx\n",(unsigned long long)h);}else fprintf(logfile,"DUMP_OPEN_FAILED %016llx\n",(unsigned long long)h);}
  }
 }
}
static void on_bind(command_list*c,pipeline_stage,pipeline p){if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(active())states[c].pipe=p.handle;}
static void on_destroy_list(command_list*c){std::lock_guard<std::mutex> l(mx);states.erase(c);}
static void emit(command_list*c,resource_view v,const char*kind,unsigned slot){
 auto it=views.find(v.handle);if(it==views.end())return;
 auto t=textures.find(it->second.res);if(t==textures.end())return;
 uint64_t p=states[c].pipe;uint64_t key=p^(it->second.res*0x9e3779b97f4a7c15ull)^(uint64_t(slot)<<32)^hash(kind,strlen(kind));
 if(!seen.insert(key).second)return;
 if(lines++<20000)fprintf(logfile,"BIND frame=%u pipe=%llx %s slot=%u view=%llx res=%llx %ux%u fmt=%u\n",frame,(unsigned long long)p,kind,slot,(unsigned long long)v.handle,(unsigned long long)it->second.res,t->second.w,t->second.h,it->second.fmt);
}
static void on_rt(command_list*c,uint32_t n,const resource_view*v,resource_view ds){if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(!active())return;for(uint32_t i=0;i<n;i++)emit(c,v[i],"RTV",i);emit(c,ds,"DSV",0);}
static void on_push(command_list*c,shader_stage,pipeline_layout,uint32_t param,const descriptor_table_update&u){
 if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(!active()||!u.descriptors)return;
 if(u.type!=descriptor_type::shader_resource_view&&u.type!=descriptor_type::unordered_access_view)return;
 auto*v=(const resource_view*)u.descriptors;for(uint32_t i=0;i<std::min(u.count,256u);i++)emit(c,v[i],u.type==descriptor_type::shader_resource_view?"PUSH_SRV":"PUSH_UAV",param*4096+u.binding+i);
}
static void on_tables(command_list*c,shader_stage,pipeline_layout layout,uint32_t first,uint32_t n,const descriptor_table*t,uint32_t,const uint32_t*){
 if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(!active())return;
 for(uint32_t i=0;i<n;i++){uint64_t p=states[c].pipe;uint64_t key=p^(t[i].handle*0x517cc1b727220a95ull)^(uint64_t(first+i)<<32);if(seen.insert(key).second&&lines++<20000)fprintf(logfile,"TABLE frame=%u pipe=%llx layout=%llx param=%u table=%llx\n",frame,(unsigned long long)p,(unsigned long long)layout.handle,first+i,(unsigned long long)t[i].handle);}
}
static bool on_update(device*d,uint32_t n,const descriptor_table_update*u){
 if(!dx(d))return false;std::lock_guard<std::mutex> l(mx);if(!active())return false;
 for(uint32_t j=0;j<n;j++){auto&a=u[j];if(!a.descriptors||(a.type!=descriptor_type::shader_resource_view&&a.type!=descriptor_type::unordered_access_view))continue;
 auto*v=(const resource_view*)a.descriptors;for(uint32_t i=0;i<std::min(a.count,256u);i++){auto it=views.find(v[i].handle);if(it==views.end())continue;uint64_t key=a.table.handle^(it->second.res*0x94d049bb133111ebull)^(uint64_t(a.binding+i)<<32);if(seen.insert(key).second&&lines++<20000)fprintf(logfile,"UPDATE table=%llx binding=%u type=%u view=%llx res=%llx\n",(unsigned long long)a.table.handle,a.binding+i,(unsigned)a.type,(unsigned long long)v[i].handle,(unsigned long long)it->second.res);}}
 return false;
}
static bool on_copy(device*d,uint32_t n,const descriptor_table_copy*a){if(!dx(d))return false;std::lock_guard<std::mutex> l(mx);if(!active()||copies>=128)return false;for(uint32_t i=0;i<n&&copies<128;i++){auto&v=a[i];auto key=v.source_table.handle^(v.dest_table.handle*0x2545f4914f6cdd1dull)^(uint64_t(v.dest_binding)<<32)^v.source_binding;if(seen.insert(key).second&&copies++<128)fprintf(logfile,"COPY src=%llx:%u dst=%llx:%u count=%u\n",(unsigned long long)v.source_table.handle,v.source_binding,(unsigned long long)v.dest_table.handle,v.dest_binding,v.count);}return false;}
static void present(effect_runtime*){std::lock_guard<std::mutex> l(mx);++frame;if(logfile&&frame%120==0){fprintf(logfile,"FRAME %u textures=%zu views=%zu shaders=%u binding_events=%u copies=%u resource_events=%u view_events=%u pipeline_events=%u\n",frame,textures.size(),views.size(),dumps,lines,copies,resource_lines,view_lines,pipeline_lines);fflush(logfile);}}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){
 if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;
 wchar_t path[MAX_PATH];DWORD n=GetModuleFileNameW(m,path,MAX_PATH);if(n&&n<MAX_PATH){std::wstring p(path,n);p.resize(p.find_last_of(L'.'));logfile=_wfopen((p+L".log").c_str(),L"w");dir=p+L"-shaders";CreateDirectoryW(dir.c_str(),nullptr);}
 if(logfile){fprintf(logfile,"Legion DX12 Probe v0.2\n");fflush(logfile);}
 using reshade::addon_event;
 reshade::register_event<addon_event::init_resource>(on_resource);
 reshade::register_event<addon_event::destroy_resource>(on_destroy_resource);
 reshade::register_event<addon_event::init_resource_view>(on_view);
 reshade::register_event<addon_event::destroy_resource_view>(on_destroy_view);
 reshade::register_event<addon_event::init_pipeline>(on_pipeline);
 reshade::register_event<addon_event::bind_pipeline>(on_bind);
 reshade::register_event<addon_event::destroy_command_list>(on_destroy_list);
 reshade::register_event<addon_event::bind_render_targets_and_depth_stencil>(on_rt);
 reshade::register_event<addon_event::push_descriptors>(on_push);
 reshade::register_event<addon_event::bind_descriptor_tables>(on_tables);
 reshade::register_event<addon_event::update_descriptor_tables>(on_update);
 reshade::register_event<addon_event::copy_descriptor_tables>(on_copy);
 reshade::register_event<addon_event::reshade_present>(present);
 }else if(reason==DLL_PROCESS_DETACH){reshade::unregister_addon(m);if(logfile)fclose(logfile);}
 return TRUE;
}
