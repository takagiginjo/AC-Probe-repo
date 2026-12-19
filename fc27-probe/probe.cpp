#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <string>
#include <cstdio>
#include <cstdint>
#include <algorithm>
using namespace reshade::api;
extern "C" __declspec(dllexport) const char *NAME = "FC27 DX12 Probe";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "On-demand shader and command trace; no graphics changes.";
struct Shader { uint64_t hash; char type; std::vector<unsigned char> bytes; };
static std::mutex mx;
static std::unordered_map<uint64_t,Shader> shaders;
static std::vector<std::string> events;
static std::atomic<int> armed{0};
static size_t cached=0, dropped=0;
static char status_text[256]="Ready. Capture during a match.";
static std::wstring root;
static uint64_t hash_bytes(const void *p,size_t n) { uint64_t h=14695981039346656037ull;auto b=(const unsigned char *)p;while(n--){h^=*b++;h*=1099511628211ull;}return h; }
static void init_pipe(device *dev,pipeline_layout,uint32_t n,const pipeline_subobject *subs,pipeline p) {
 if(dev->get_api()!=device_api::d3d12 || !subs || !p.handle) return;
 for(uint32_t i=0;i<n;i++) {
  char stage = subs[i].type==pipeline_subobject_type::pixel_shader?'P':subs[i].type==pipeline_subobject_type::compute_shader?'C':0;
  if(!stage || !subs[i].data || !subs[i].count) continue;
  const auto &d=*(const shader_desc*)subs[i].data;
  if(!d.code || !d.code_size || d.code_size>1024*1024) continue;
  std::lock_guard<std::mutex> guard(mx);
  if(shaders.count(p.handle)) continue;
  if(cached+d.code_size>128ull*1024*1024 || shaders.size()>=10000) { ++dropped; continue; }
  Shader sh; sh.type=stage; sh.hash=hash_bytes(d.code,d.code_size);
  auto bytes=(const unsigned char*)d.code; sh.bytes.assign(bytes,bytes+d.code_size);
  cached+=d.code_size; shaders.emplace(p.handle,std::move(sh));
 }
}
static void bind(command_list *cmd,pipeline_stage stage,pipeline p) {
 if(!armed.load(std::memory_order_relaxed)==2||cmd->get_device()->get_api()!=device_api::d3d12) return;
 std::lock_guard<std::mutex> guard(mx);
 if(events.size()>=30000) return;
 char s[160];snprintf(s,sizeof(s),"bind cmd=%p stage=%u pipeline=%llx",cmd,unsigned(stage),(unsigned long long)p.handle);events.emplace_back(s);
}
static bool draw(command_list *cmd,uint32_t vertices,uint32_t instances,uint32_t,uint32_t) {
 if(armed.load(std::memory_order_relaxed)==2&&cmd->get_device()->get_api()==device_api::d3d12){std::lock_guard<std::mutex> g(mx);if(events.size()<30000){char s[120];snprintf(s,sizeof(s),"draw cmd=%p vertices=%u instances=%u",cmd,vertices,instances);events.emplace_back(s);}}return false;
}
static bool draw_indexed(command_list *cmd,uint32_t indices,uint32_t instances,uint32_t,int32_t,uint32_t) {
 if(armed.load(std::memory_order_relaxed)==2 && cmd->get_device()->get_api()==device_api::d3d12){std::lock_guard<std::mutex> g(mx);if(events.size()<30000){char s[120];snprintf(s,sizeof(s),"draw_indexed cmd=%p indices=%u instances=%u",cmd,indices,instances);events.emplace_back(s);}}return false;
}
static bool dispatch(command_list *cmd,uint32_t x,uint32_t y,uint32_t z) {
 if(armed.load(std::memory_order_relaxed)==2&&cmd->get_device()->get_api()==device_api::d3d12){std::lock_guard<std::mutex> g(mx);if(events.size()<30000){char s[120];snprintf(s,sizeof(s),"dispatch cmd=%p groups=%u,%u,%u",cmd,x,y,z);events.emplace_back(s);}}return false;
}
static void present(effect_runtime *runtime) {
 if(runtime->get_device()->get_api()!=device_api::d3d12) return;
 if(armed.load()==1){armed=2;return;}
 if(armed.load()!=2) return;
 armed=0;
 std::lock_guard<std::mutex> guard(mx);
 auto capture_id=GetTickCount64();wchar_t name[96];swprintf(name,96,L"FC27-Probe-%llu",(unsigned long long)capture_id);
 std::wstring folder=root+L"\\"+name;
 if(!CreateDirectoryW(folder.c_str(),nullptr)){snprintf(status_text,sizeof(status_text),"Could not create capture folder; check permissions.");events.clear();return;}
 FILE *f=_wfopen((folder+L"\\timeline.txt").c_str(),L"w");
 if(f){fprintf(f,"FC27 DX12 probe: pipelines=%zu cached_bytes=%zu dropped=%zu events=%zu\n",shaders.size(),cached,dropped,events.size());
 for(const auto &pair:shaders)fprintf(f,"pipeline=%llx shader=%c_%016llx.cso bytes=%zu\n",(unsigned long long)pair.first,pair.second.type,(unsigned long long)pair.second.hash,pair.second.bytes.size());
 for(auto &s:events)fprintf(f,"%s\n",s.c_str());fclose(f);}
 size_t saved=0;
 for(const auto &pair:shaders){const auto &s=pair.second;wchar_t fn[80];swprintf(fn,80,L"\\%c_%016llx.cso",wchar_t(s.type),(unsigned long long)s.hash);FILE *out=_wfopen((folder+fn).c_str(),L"wb");if(out){if(fwrite(s.bytes.data(),1,s.bytes.size(),out)==s.bytes.size())++saved;fclose(out);}}
 snprintf(status_text,sizeof(status_text),"Capture saved: FC27-Probe-%llu (%zu shader entries).",(unsigned long long)capture_id,saved);
 events.clear();
}
static void overlay(effect_runtime *) {
 ImGui::TextUnformatted("FC 27 DX12 probe - diagnostic only");
 ImGui::TextWrapped("During an offline match, click Capture once, close the overlay, and wait for the folder.");
 {std::lock_guard<std::mutex> guard(mx);ImGui::Text("Cached pipelines: %zu; dropped: %zu",shaders.size(),dropped);ImGui::TextWrapped("%s",status_text);}
 if(ImGui::Button("Capture next frame")){std::lock_guard<std::mutex> guard(mx);events.clear();armed=1;snprintf(status_text,sizeof(status_text),"Capture armed.");}
}
BOOL APIENTRY DllMain(HMODULE module,DWORD why,LPVOID) {
 if(why==DLL_PROCESS_ATTACH){DisableThreadLibraryCalls(module);wchar_t path[MAX_PATH];DWORD n=GetModuleFileNameW(module,path,MAX_PATH);if(n&&n<MAX_PATH){root.assign(path,n);auto pos=root.find_last_of(L"\\/");if(pos!=std::wstring::npos)root.resize(pos);}if(!reshade::register_addon(module))return FALSE;
 reshade::register_event<reshade::addon_event::init_pipeline>(init_pipe);
 reshade::register_event<reshade::addon_event::bind_pipeline>(bind);
 reshade::register_event<reshade::addon_event::draw>(draw);
 reshade::register_event<reshade::addon_event::draw_indexed>(draw_indexed);
 reshade::register_event<reshade::addon_event::dispatch>(dispatch);
 reshade::register_event<reshade::addon_event::reshade_present>(present);
 reshade::register_overlay("FC27 DX12 Probe",overlay);
 }else if(why==DLL_PROCESS_DETACH){reshade::unregister_overlay("FC27 DX12 Probe",overlay);reshade::unregister_addon(module);}
 return TRUE;
}