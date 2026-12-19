#include <windows.h>
#include <reshade.hpp>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <memory>
#include <cwchar>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>
#include <algorithm>
#include <utility>
using namespace reshade::api;
#ifdef BLACKFLAG_RESYNCED_PROBE
extern "C" __declspec(dllexport) const char *NAME="Black Flag Resynced DX12 Probe";
static constexpr const char *probe_banner="Black Flag Resynced DX12 Probe v0.2 - targeted AO bindings";
#else
extern "C" __declspec(dllexport) const char *NAME="FC27 Targeted Probe";
static constexpr const char *probe_banner="FC27 Targeted Probe v0.5";
#endif
extern "C" __declspec(dllexport) const char *DESCRIPTION="Read-only DX12 resource and pipeline survey.";
static std::mutex mx;
static FILE *logfile=nullptr;
static std::wstring dir;
static unsigned sequence=0; static unsigned remaining=0; static bool key_down=false; static unsigned frame=0, lines=0, dumps=0, copies=0, resource_lines=0, view_lines=0, pipeline_lines=0;
struct Tex {unsigned w,h,f;};
struct View {uint64_t res; unsigned fmt;};
struct Range {unsigned param,binding,count,type;};
struct Table {uint64_t layout=0; descriptor_table table={0};};
struct State {uint64_t pipe=0,compute=0; std::unordered_map<unsigned,Table> graphics_tables,compute_tables; std::vector<resource_view> rt;};
struct Entry {uint64_t res=0; unsigned fmt=0,type=0;};
static std::unordered_map<uint64_t,std::vector<Range>> layouts;
static std::unordered_map<uint64_t,std::unordered_map<uint32_t,Entry>> heaps;
using ShaderBytes=std::shared_ptr<std::vector<unsigned char>>;
static std::unordered_map<uint64_t,std::vector<std::pair<uint64_t,ShaderBytes>>> bytecodes;
static std::unordered_map<uint64_t,ShaderBytes> unique_bytes;
static std::unordered_map<uint64_t,unsigned> candidate_visits;
static std::atomic<bool> capturing{false};
static unsigned candidate_count=0;
static std::unordered_set<uint64_t> candidate_dumped;
static std::unordered_set<uint64_t> focus_seen,focus_dumped;
static size_t stored_bytes=0;
static unsigned focus_lines=0;
static unsigned post_lines=0;
static std::unordered_set<uint64_t> post_seen,post_dumped;
static bool ao_target(uint64_t h){
#ifdef BLACKFLAG_RESYNCED_PROBE
 return h==0xbdcd2e89fad9f930ull||h==0x6d87ff503cc5b599ull||h==0xc10abb39eb70a2caull||h==0x6892e5355f0387e9ull||h==0xd6e73a7d78d4e37dull;
#else
 return h==0x599e8946c5916607ull||h==0x05e9b91a3a3efb7aull;
#endif
}
static std::unordered_set<uint64_t> ao_pipes,ao_dumped,ao_seen;
static bool candidate(unsigned f){
#ifdef BLACKFLAG_RESYNCED_PROBE
 // DXGI RG velocity formats plus commonly used depth/typeless views.
 // These are candidates only: the actual vector encoding must be validated.
 if((f>=39&&f<=47)||(f>=53&&f<=59))return true;
#endif
 return (f>=33&&f<=38)||f==16||f==15||f==17||f==18;
}
static bool location(device*d,descriptor_table t,unsigned binding,descriptor_heap &heap,uint32_t &offset){if(!t.handle)return false;d->get_descriptor_heap_offset(t,binding,0,&heap,&offset);return heap.handle!=0;}

static std::unordered_map<uint64_t,Tex> textures;
static std::unordered_map<uint64_t,View> views;
static std::unordered_map<command_list*,State> states;
static std::unordered_set<uint64_t> seen, dumped;
static uint64_t hash(const void *p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static bool dx(device *d){return d->get_api()==device_api::d3d12;}
static bool active(){return logfile!=nullptr;}
static void on_resource(device*d,const resource_desc&r,const subresource_data*,resource_usage,resource h){
 if(!dx(d)||(r.type!=resource_type::texture_2d&&r.type!=resource_type::texture_3d))return;
 std::lock_guard<std::mutex> l(mx);if(!active())return;
 textures[h.handle]={r.texture.width,r.texture.height,(unsigned)r.texture.format};
 if(resource_lines++<3000)fprintf(logfile,"RESOURCE %llx %ux%u fmt=%u usage=%x\n",(unsigned long long)h.handle,r.texture.width,r.texture.height,(unsigned)r.texture.format,(unsigned)r.usage);
}
static void on_destroy_resource(device*d,resource r){if(!dx(d))return;std::lock_guard<std::mutex> l(mx);textures.erase(r.handle);}
static void on_view(device*d,resource r,resource_usage usage,const resource_view_desc&v,resource_view h){
 if(!dx(d))return;std::lock_guard<std::mutex> l(mx);if(!active())return;
 views.erase(h.handle);if(!textures.count(r.handle))return;
 views[h.handle]={r.handle,(unsigned)v.format};
 if(view_lines++<3000)fprintf(logfile,"VIEW %llx resource=%llx fmt=%u usage=%x\n",(unsigned long long)h.handle,(unsigned long long)r.handle,(unsigned)v.format,(unsigned)usage);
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
   if(pipeline_lines++<30000)fprintf(logfile,"PIPE %llx layout=%llx %s hash=%016llx bytes=%zu\n",(unsigned long long)p.handle,(unsigned long long)layout.handle,cs?"CS":"PS",(unsigned long long)h,a[k].code_size);
   auto u=unique_bytes.find(h);
   if(u==unique_bytes.end()&&stored_bytes+a[k].code_size<=128ull*1024*1024){auto*b=(const unsigned char*)a[k].code;u=unique_bytes.emplace(h,std::make_shared<std::vector<unsigned char>>(b,b+a[k].code_size)).first;stored_bytes+=a[k].code_size;}
   if(u!=unique_bytes.end()){auto&list=bytecodes[p.handle];bool exists=false;for(auto&x:list)if(x.first==h)exists=true;if(!exists)list.push_back({h,u->second});}
   if(ao_target(h)){ao_pipes.insert(p.handle);if(ao_dumped.insert(h).second){wchar_t name[96];swprintf(name,96,L"\\AO_%016llx.cso",(unsigned long long)h);FILE*f=_wfopen((dir+name).c_str(),L"wb");if(f){fwrite(a[k].code,1,a[k].code_size,f);fclose(f);}fprintf(logfile,"AO_SHADER pipe=%llx hash=%016llx layout=%llx\n",(unsigned long long)p.handle,(unsigned long long)h,(unsigned long long)layout.handle);}}
   if(false){wchar_t name[96];swprintf(name,96,L"\\%ls_%016llx.cso",cs?L"CS":L"PS",(unsigned long long)h);FILE*f=_wfopen((dir+name).c_str(),L"wb");if(f){size_t wrote=fwrite(a[k].code,1,a[k].code_size,f);fclose(f);if(wrote==a[k].code_size)++dumps;else fprintf(logfile,"DUMP_WRITE_FAILED %016llx\n",(unsigned long long)h);}else fprintf(logfile,"DUMP_OPEN_FAILED %016llx\n",(unsigned long long)h);}
  }
 }
}
static void on_bind(command_list*c,pipeline_stage stage,pipeline p){if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(!active())return;auto &st=states[c];if(unsigned(stage)&unsigned(pipeline_stage::compute_shader))st.compute=p.handle;if(unsigned(stage)&unsigned(pipeline_stage::pixel_shader))st.pipe=p.handle;}
static void on_layout(device*d,uint32_t n,const pipeline_layout_param*p,pipeline_layout h){
 if(!dx(d))return;std::lock_guard<std::mutex> l(mx);auto &out=layouts[h.handle];out.clear();
 for(unsigned i=0;i<n;i++){auto add=[&](const descriptor_range&r){if(r.type==descriptor_type::shader_resource_view||r.type==descriptor_type::unordered_access_view)out.push_back({i,r.binding,std::min(r.count,256u),unsigned(r.type)});};
 if(p[i].type==pipeline_layout_param_type::descriptor_table)for(unsigned j=0;j<p[i].descriptor_table.count;j++)add(p[i].descriptor_table.ranges[j]);
 if(p[i].type==pipeline_layout_param_type::descriptor_table_with_flags)for(unsigned j=0;j<p[i].descriptor_table_with_flags.count;j++)add(p[i].descriptor_table_with_flags.ranges[j]);
 }}
static void on_destroy_layout(device*d,pipeline_layout h){if(!dx(d))return;std::lock_guard<std::mutex> l(mx);layouts.erase(h.handle);}
static void on_destroy_pipe(device*d,pipeline p){if(!dx(d))return;std::lock_guard<std::mutex> l(mx);ao_pipes.erase(p.handle);auto i=bytecodes.find(p.handle);if(i!=bytecodes.end()){bytecodes.erase(i);}}

static void on_destroy_list(command_list*c){std::lock_guard<std::mutex> l(mx);states.erase(c);}
static void emit(command_list*c,resource_view v,const char*kind,unsigned slot){
 auto it=views.find(v.handle);if(it==views.end())return;
 auto t=textures.find(it->second.res);if(t==textures.end())return;
 uint64_t p=states[c].pipe;uint64_t key=p^(it->second.res*0x9e3779b97f4a7c15ull)^(uint64_t(slot)<<32)^hash(kind,strlen(kind));
 if(!seen.insert(key).second)return;
 if(remaining&&lines++<20000)fprintf(logfile,"BIND frame=%u pipe=%llx %s slot=%u view=%llx res=%llx %ux%u fmt=%u\n",frame,(unsigned long long)p,kind,slot,(unsigned long long)v.handle,(unsigned long long)it->second.res,t->second.w,t->second.h,it->second.fmt);
}
static void on_rt(command_list*c,uint32_t n,const resource_view*v,resource_view ds){if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(!active())return;states[c].rt.clear();if(v)for(uint32_t i=0;i<n;i++){states[c].rt.push_back(v[i]);emit(c,v[i],"RTV",i);}emit(c,ds,"DSV",0);}
static bool on_begin(command_list*c,uint32_t n,const render_pass_render_target_desc*v,const render_pass_depth_stencil_desc*ds,render_pass_flags){if(!dx(c->get_device()))return false;std::lock_guard<std::mutex> l(mx);auto&st=states[c];st.rt.clear();if(v&&n<=8)for(unsigned i=0;i<n;i++)st.rt.push_back(v[i].view);return false;}
static bool on_end(command_list*c){if(!dx(c->get_device()))return false;std::lock_guard<std::mutex> l(mx);states[c].rt.clear();return false;}
static void on_push(command_list*c,shader_stage,pipeline_layout,uint32_t param,const descriptor_table_update&u){
 if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(!active()||!u.descriptors)return;
 if(u.type!=descriptor_type::shader_resource_view&&u.type!=descriptor_type::unordered_access_view)return;
 auto*v=(const resource_view*)u.descriptors;for(uint32_t i=0;i<std::min(u.count,256u);i++)emit(c,v[i],u.type==descriptor_type::shader_resource_view?"PUSH_SRV":"PUSH_UAV",param*4096+u.binding+i);
}
static void on_tables(command_list*c,shader_stage stage,pipeline_layout layout,uint32_t first,uint32_t n,const descriptor_table*t,uint32_t,const uint32_t*){
 if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(!active())return;
 for(uint32_t i=0;i<n;i++){auto &st=states[c];if(unsigned(stage)&unsigned(shader_stage::compute))st.compute_tables[first+i]={layout.handle,t[i]};if(unsigned(stage)&unsigned(shader_stage::all_graphics))st.graphics_tables[first+i]={layout.handle,t[i]};uint64_t p=states[c].pipe;uint64_t key=p^(t[i].handle*0x517cc1b727220a95ull)^(uint64_t(first+i)<<32);if(remaining&&seen.insert(key).second&&lines++<20000)fprintf(logfile,"TABLE frame=%u pipe=%llx layout=%llx param=%u table=%llx\n",frame,(unsigned long long)p,(unsigned long long)layout.handle,first+i,(unsigned long long)t[i].handle);}
}
static bool on_update(device*d,uint32_t n,const descriptor_table_update*u){
 if(!dx(d))return false;std::lock_guard<std::mutex> l(mx);if(!active())return false;
 for(unsigned j=0;j<n;j++){auto&a=u[j];if(!a.descriptors)continue;
 descriptor_heap heap={0};uint32_t offset=0;if(!location(d,a.table,a.binding,heap,offset))continue;
 auto &map=heaps[heap.handle];bool tex=a.type==descriptor_type::shader_resource_view||a.type==descriptor_type::unordered_access_view;
 for(unsigned i=0;i<a.count;i++){map.erase(offset+i);if(!tex)continue;auto v=((const resource_view*)a.descriptors)[i];auto it=views.find(v.handle);if(it!=views.end())map[offset+i]={it->second.res,it->second.fmt,unsigned(a.type)};}
 }return false;
}
static bool on_copy(device*d,uint32_t n,const descriptor_table_copy*a){
 if(!dx(d))return false;std::lock_guard<std::mutex> l(mx);if(!active())return false;
 for(unsigned j=0;j<n;j++){auto &v=a[j];descriptor_heap sh={0},dh={0};uint32_t so=0,doo=0;if(!location(d,v.source_table,v.source_binding,sh,so)||!location(d,v.dest_table,v.dest_binding,dh,doo))continue;
 auto &src=heaps[sh.handle];std::vector<Entry> tmp;tmp.reserve(v.count);for(unsigned i=0;i<v.count;i++){auto it=src.find(so+i);tmp.push_back(it==src.end()?Entry{}:it->second);}
 auto &dst=heaps[dh.handle];for(unsigned i=0;i<v.count;i++){dst.erase(doo+i);if(tmp[i].res)dst[doo+i]=tmp[i];}
 }return false;
}
static void capture(command_list*c,bool compute,bool fullscreen=false,unsigned count=0,unsigned instances=0,bool indexed=false,unsigned gx=0,unsigned gy=0,unsigned gz=0){
#ifndef BLACKFLAG_RESYNCED_PROBE
 if(!capturing.load(std::memory_order_relaxed))return;
#endif
 if(!dx(c->get_device()))return;std::lock_guard<std::mutex> l(mx);if(!active())return;
 auto si=states.find(c);if(si==states.end())return;auto &st=si->second;auto p=compute?st.compute:st.pipe;if(!p)return;
#ifdef BLACKFLAG_RESYNCED_PROBE
 if(!compute||!ao_pipes.count(p)||frame%60!=0)return;
#else
 if(!remaining)return; if(sequence++<12000)fprintf(logfile,"PASS frame=%u seq=%u pipe=%llx stage=%s fullscreen=%u target=%u\n",frame,sequence,(unsigned long long)p,compute?"CS":"PS",unsigned(fullscreen),unsigned(ao_pipes.count(p))); if(!ao_pipes.count(p)&&!compute&&!fullscreen)return; if(ao_pipes.count(p)) fprintf(logfile,"TARGET frame=%u pipe=%llx stage=%s count=%u inst=%u indexed=%u groups=%u,%u,%u rt=%zu\n",frame,(unsigned long long)p,compute?"CS":"PS",count,instances,unsigned(indexed),gx,gy,gz,st.rt.size());
 if(!ao_pipes.count(p)&&candidate_visits[p]++>=3)return;
#endif
 struct Hit{Entry e;unsigned param,slot;};std::vector<Hit> hits;bool found=false;
 auto &tables=compute?st.compute_tables:st.graphics_tables;
 for(auto &t:tables){auto li=layouts.find(t.second.layout);if(li==layouts.end())continue;for(auto &r:li->second){if(r.param!=t.first)continue;descriptor_heap heap={0};uint32_t offset=0;if(!location(c->get_device(),t.second.table,r.binding,heap,offset))continue;auto hi=heaps.find(heap.handle);if(hi==heaps.end())continue;
 for(unsigned j=0;j<r.count;j++){auto it=hi->second.find(offset+j);if(it==hi->second.end()||!textures.count(it->second.res))continue;auto e=it->second;if(e.type!=r.type)continue;found|=candidate(e.fmt);hits.push_back({e,r.param,r.binding+j});}}}
 if(!compute)for(unsigned i=0;i<st.rt.size();i++){auto it=views.find(st.rt[i].handle);
#ifndef BLACKFLAG_RESYNCED_PROBE
 if(it==views.end()&&st.rt[i].handle){auto*d=c->get_device();auto r=d->get_resource_from_view(st.rt[i]);if(r.handle){auto desc=d->get_resource_desc(r);if(desc.type==resource_type::texture_2d){textures[r.handle]={desc.texture.width,desc.texture.height,unsigned(desc.texture.format)};auto v=d->get_resource_view_desc(st.rt[i]);it=views.emplace(st.rt[i].handle,View{r.handle,unsigned(v.format)}).first;}}}
#endif
 if(it==views.end()||!textures.count(it->second.res))continue;found|=candidate(it->second.fmt);hits.push_back({{it->second.res,it->second.fmt,99},999,i});}
 #ifdef BLACKFLAG_RESYNCED_PROBE
 for(auto &h:hits){auto t=textures.find(h.e.res);if(t==textures.end())continue;uint64_t key=p^(h.e.res*0x9e3779b97f4a7c15ull)^(uint64_t(h.param)<<40)^(uint64_t(h.slot)<<24)^(uint64_t(h.e.type)<<8);if(ao_seen.size()>=4096||!ao_seen.insert(key).second)continue;fprintf(logfile,"AO_BIND frame=%u pipe=%llx param=%u slot=%u type=%u res=%llx %ux%u fmt=%u\n",frame,(unsigned long long)p,h.param,h.slot,h.e.type,(unsigned long long)h.e.res,t->second.w,t->second.h,h.e.fmt);}
 fflush(logfile);return;
#endif
 if(ao_pipes.count(p))for(auto &h:hits){auto t=textures.find(h.e.res);if(t!=textures.end()&&focus_lines++<20000)fprintf(logfile,"TARGET_BIND frame=%u pipe=%llx param=%u slot=%u type=%u res=%llx %ux%u fmt=%u\n",frame,(unsigned long long)p,h.param,h.slot,h.e.type,(unsigned long long)h.e.res,t->second.w,t->second.h,h.e.fmt);}
 bool hdr=false,output=false,large=false; for(auto &h:hits){auto t=textures.find(h.e.res);if(t==textures.end())continue;large|=t->second.w>=640&&t->second.h>=360;auto f=h.e.fmt;bool color=f==10||f==26||f==28||f==29||f==87||f==91;hdr|=(f==10||f==26||f==54);output|=color&&(h.e.type==unsigned(descriptor_type::unordered_access_view)||h.e.type==99);}
 #ifndef BLACKFLAG_RESYNCED_PROBE
 if((compute||fullscreen)&&large&&candidate_count<240){
  ++candidate_count;
  fprintf(logfile,"CANDIDATE frame=%u seq=%u pipe=%llx stage=%s count=%u inst=%u indexed=%u groups=%u,%u,%u rt=%zu colorout=%u rg=%u\n",frame,sequence,(unsigned long long)p,compute?"CS":"PS",count,instances,unsigned(indexed),gx,gy,gz,st.rt.size(),unsigned(output),unsigned(found));
  unsigned logged=0;for(auto&h:hits){auto t=textures.find(h.e.res);if(t==textures.end()||t->second.w<16||t->second.h<16||logged>=96)continue;++logged;
   fprintf(logfile,"INPUT frame=%u seq=%u pipe=%llx param=%u slot=%u type=%u res=%llx %ux%u fmt=%u\n",frame,sequence,(unsigned long long)p,h.param,h.slot,h.e.type,(unsigned long long)h.e.res,t->second.w,t->second.h,h.e.fmt);}
  auto it=bytecodes.find(p);if(it!=bytecodes.end())for(auto&x:it->second){if(candidate_dumped.size()>=256||!candidate_dumped.insert(x.first).second)continue;wchar_t name[96];swprintf(name,96,L"\\CANDIDATE_%016llx.cso",(unsigned long long)x.first);FILE*f=_wfopen((dir+name).c_str(),L"wb");if(f){fwrite(x.second->data(),1,x.second->size(),f);fclose(f);++dumps;}fprintf(logfile,"CANDIDATE_SHADER pipe=%llx hash=%016llx\n",(unsigned long long)p,(unsigned long long)x.first);}
 }
#endif
 if((compute||fullscreen)&&large&&output&&post_lines<6000&&post_seen.insert(p).second){
  for(auto &h:hits){if(post_lines>=6000)break;auto t=textures.find(h.e.res);if(t==textures.end())continue;++post_lines;fprintf(logfile,"POST frame=%u pipe=%llx stage=%s param=%u slot=%u type=%u res=%llx %ux%u fmt=%u\n",frame,(unsigned long long)p,compute?"CS":"PS",h.param,h.slot,h.e.type,(unsigned long long)h.e.res,t->second.w,t->second.h,h.e.fmt);}
  auto it=bytecodes.find(p);if(it!=bytecodes.end())for(auto &x:it->second){if(post_dumped.size()>=128||!post_dumped.insert(x.first).second)continue;wchar_t name[96];swprintf(name,96,L"\\\\POST_%016llx.cso",(unsigned long long)x.first);FILE*f=_wfopen((dir+name).c_str(),L"wb");if(f){fwrite(x.second->data(),1,x.second->size(),f);fclose(f);fprintf(logfile,"POST_SHADER pipe=%llx hash=%016llx\n",(unsigned long long)p,(unsigned long long)x.first);}}
 }
 if(!large||!found||focus_lines>=8000)return;
 for(auto &h:hits){auto t=textures.find(h.e.res);uint64_t key=p^(h.e.res*0x9e3779b97f4a7c15ull)^(uint64_t(h.param)<<40)^(uint64_t(h.slot)<<24)^(uint64_t(h.e.type)<<8);if(!focus_seen.insert(key).second)continue;
 if(focus_lines++>=8000)break;fprintf(logfile,"FOCUS frame=%u pipe=%llx stage=%s param=%u slot=%u type=%u res=%llx %ux%u fmt=%u candidate=%u\n",frame,(unsigned long long)p,compute?"CS":"PS",h.param,h.slot,h.e.type,(unsigned long long)h.e.res,t->second.w,t->second.h,h.e.fmt,unsigned(candidate(h.e.fmt)));}
 auto it=bytecodes.find(p);if(it!=bytecodes.end())for(auto &x:it->second){if(focus_dumped.size()>=128||!focus_dumped.insert(x.first).second)continue;wchar_t name[96];swprintf(name,96,L"\\FOCUS_%016llx.cso",(unsigned long long)x.first);FILE*f=_wfopen((dir+name).c_str(),L"wb");if(f){fwrite(x.second->data(),1,x.second->size(),f);fclose(f);fprintf(logfile,"FOCUS_SHADER pipe=%llx hash=%016llx\n",(unsigned long long)p,(unsigned long long)x.first);}}
}
static bool draw(command_list*c,uint32_t vertices,uint32_t instances,uint32_t,uint32_t){capture(c,false,instances==1&&(vertices==3||vertices==4||vertices==6),vertices,instances,false);return false;}
static bool indexed(command_list*c,uint32_t indices,uint32_t instances,uint32_t,int32_t,uint32_t){capture(c,false,instances==1&&indices==6,indices,instances,true);return false;}
static bool dispatch(command_list*c,uint32_t x,uint32_t y,uint32_t z){{std::lock_guard<std::mutex> l(mx);if(remaining&&logfile&&sequence<12000)fprintf(logfile,"DISPATCH frame=%u seq=%u groups=%u,%u,%u\n",frame,sequence+1,x,y,z);}capture(c,true,false,0,0,false,x,y,z);return false;}
static void present(effect_runtime*){std::lock_guard<std::mutex> l(mx);++frame;if(remaining){--remaining;if(!remaining&&logfile){capturing=false;fprintf(logfile,"CAPTURE END\n");fflush(logfile);}} bool down=(GetAsyncKeyState(VK_F8)&0x8000)!=0;if(down&&!key_down){remaining=4;capturing=true;candidate_visits.clear();candidate_count=0;focus_lines=0;sequence=0;post_lines=0;post_seen.clear();focus_seen.clear();if(logfile)fprintf(logfile,"CAPTURE START frame=%u\n",frame);}key_down=down;if(logfile&&frame%120==0){fprintf(logfile,"FRAME %u textures=%zu views=%zu shaders=%u binding_events=%u copies=%u resource_events=%u view_events=%u pipeline_events=%u\n",frame,textures.size(),views.size(),dumps,lines,copies,resource_lines,view_lines,pipeline_lines);fflush(logfile);}}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){
 if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;
 wchar_t path[MAX_PATH];DWORD n=GetModuleFileNameW(m,path,MAX_PATH);if(n&&n<MAX_PATH){std::wstring p(path,n);p.resize(p.find_last_of(L'.'));logfile=_wfopen((p+L".log").c_str(),L"w");dir=p+L"-shaders";CreateDirectoryW(dir.c_str(),nullptr);}
 if(logfile){fprintf(logfile,"%s\n",probe_banner);fflush(logfile);}
 using reshade::addon_event;
 reshade::register_event<addon_event::init_resource>(on_resource);
 reshade::register_event<addon_event::destroy_resource>(on_destroy_resource);
 reshade::register_event<addon_event::init_resource_view>(on_view);
 reshade::register_event<addon_event::destroy_resource_view>(on_destroy_view);
 reshade::register_event<addon_event::init_pipeline>(on_pipeline);
 reshade::register_event<addon_event::destroy_pipeline>(on_destroy_pipe);
 reshade::register_event<addon_event::init_pipeline_layout>(on_layout);
 reshade::register_event<addon_event::destroy_pipeline_layout>(on_destroy_layout);
 reshade::register_event<addon_event::reset_command_list>(on_destroy_list);
 reshade::register_event<addon_event::draw>(draw);
 reshade::register_event<addon_event::draw_indexed>(indexed);
 reshade::register_event<addon_event::dispatch>(dispatch);
 reshade::register_event<addon_event::bind_pipeline>(on_bind);
 reshade::register_event<addon_event::destroy_command_list>(on_destroy_list);
 reshade::register_event<addon_event::bind_render_targets_and_depth_stencil>(on_rt);
#ifndef BLACKFLAG_RESYNCED_PROBE
 reshade::register_event<addon_event::begin_render_pass>(on_begin);
 reshade::register_event<addon_event::end_render_pass>(on_end);
#endif
 reshade::register_event<addon_event::push_descriptors>(on_push);
 reshade::register_event<addon_event::bind_descriptor_tables>(on_tables);
 reshade::register_event<addon_event::update_descriptor_tables>(on_update);
 reshade::register_event<addon_event::copy_descriptor_tables>(on_copy);
 reshade::register_event<addon_event::reshade_present>(present);
 }else if(reason==DLL_PROCESS_DETACH){reshade::unregister_addon(m);if(logfile)fclose(logfile);}
 return TRUE;
}
