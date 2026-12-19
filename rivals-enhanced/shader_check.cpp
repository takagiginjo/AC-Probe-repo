#include <windows.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include "blur_shader.hpp"
#include "tone_shader.hpp"
bool check(const char *s,const char *entry){
 ID3DBlob *code=nullptr,*errors=nullptr;
 HRESULT hr=D3DCompile(s,strlen(s),entry,nullptr,nullptr,entry,"ps_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors);
 if(errors){fprintf(stderr,"%s",static_cast<const char*>(errors->GetBufferPointer()));errors->Release();}
 if(code)code->Release();
 printf("%s: %s\n",entry,SUCCEEDED(hr)?"passed":"failed");
 return SUCCEEDED(hr);
}
int main(){return check(kShader,"mainPS")&&check(kToneShader,"gradePS")?0:1;}
