#include <windows.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include "blur_shader.hpp"
int main(){
 ID3DBlob *code=nullptr,*errors=nullptr;
 HRESULT hr=D3DCompile(kShader,strlen(kShader),"RivalsVMB",nullptr,nullptr,"mainPS","ps_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&errors);
 if(errors){fprintf(stderr,"%s",static_cast<const char*>(errors->GetBufferPointer()));errors->Release();}
 if(code)code->Release();
 return FAILED(hr)?1:0;
}
