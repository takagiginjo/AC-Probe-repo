#include <windows.h>
#include <reshade.hpp>
#include <cstdio>
#include <cwchar>
#include <atomic>
using namespace reshade::api;
using reshade::addon_event;
extern "C" __declspec(dllexport) const char *NAME="Gughech RTSS Compatibility Probe";
extern "C" __declspec(dllexport) const char *DESCRIPTION="No-op callback registration isolation; no rendering.";
static FILE *logfile=nullptr;
static std::atomic<unsigned long long> draws{0},indexed{0},dispatches{0},presents{0},pipelines{0};
static unsigned mode=0;
static bool draw(command_list*,uint32_t,uint32_t,uint32_t,uint32_t){++draws;return false;}
static bool draw_indexed(command_list*,uint32_t,uint32_t,uint32_t,int32_t,uint32_t){++indexed;return false;}
static bool dispatch(command_list*,uint32_t,uint32_t,uint32_t){++dispatches;return false;}
static void init_pipeline(device*,pipeline_layout,uint32_t,const pipeline_subobject*,pipeline){++pipelines;}
static void present(effect_runtime*){++presents;}
static void raw_present(command_queue*,swapchain*,const rect*,const rect*,uint32_t,const rect*){++presents;}
static void report(){
 if(!logfile)return;
 fprintf(logfile,"mode=%u draws=%llu indexed=%llu dispatch=%llu pipelines=%llu presents=%llu RTSSHooks64=%s\n",mode,draws.load(),indexed.load(),dispatches.load(),pipelines.load(),presents.load(),GetModuleHandleW(L"RTSSHooks64.dll")?"loaded":"not detected");
 fflush(logfile);
}
static void runtime_init(effect_runtime*){report();}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){
 if(reason==DLL_PROCESS_ATTACH){
 if(!reshade::register_addon(m))return FALSE;
 wchar_t p[MAX_PATH]={};DWORD n=GetModuleFileNameW(m,p,MAX_PATH);
 if(n&&n<MAX_PATH){wchar_t* dot=wcsrchr(p,L'.');if(dot){*dot=0;wchar_t ini[MAX_PATH]={},lp[MAX_PATH]={};swprintf_s(ini,L"%ls.ini",p);swprintf_s(lp,L"%ls.log",p);mode=GetPrivateProfileIntW(L"Diagnostic",L"Mode",0,ini);logfile=_wfopen(lp,L"w");}}
 if(mode&1)reshade::register_event<addon_event::reshade_present>(present);
 if(mode&2){reshade::register_event<addon_event::draw>(draw);reshade::register_event<addon_event::draw_indexed>(draw_indexed);}
 if(mode&4)reshade::register_event<addon_event::dispatch>(dispatch);
 if(mode&8)reshade::register_event<addon_event::init_pipeline>(init_pipeline);
 if(mode&16)reshade::register_event<addon_event::present>(raw_present);
 if(mode&32)reshade::register_event<addon_event::init_effect_runtime>(runtime_init);
 report();
 }else if(reason==DLL_PROCESS_DETACH){
 report();reshade::unregister_addon(m);if(logfile){fclose(logfile);logfile=nullptr;}
 }return TRUE;
}
