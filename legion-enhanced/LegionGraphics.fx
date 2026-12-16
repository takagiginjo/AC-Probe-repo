#include "ReShade.fxh"
texture2D NativeVelocity : LEGION_VELOCITY;
sampler2D Vel { Texture=NativeVelocity; MinFilter=POINT; MagFilter=POINT; MipFilter=POINT; AddressU=CLAMP; AddressV=CLAMP; };
uniform bool VelocityReady < hidden=true; > = false;
uniform bool EnableMB < ui_label="Vector motion blur"; > = false;
uniform int Samples < ui_type="combo"; ui_items="Performance (16)\0Quality (24)\0"; > = 0;
uniform float Shutter < ui_type="slider"; ui_min=0.0; ui_max=1.0; ui_step=0.05; > = 0.5;
uniform float VectorScale < ui_type="slider"; ui_min=0.0; ui_max=2.0; ui_step=0.025; > = 0.1;
uniform bool FlipY = false;
uniform float MaxPixels < ui_type="slider"; ui_min=1.0; ui_max=64.0; > = 24.0;
uniform float Rejection < ui_type="slider"; ui_min=0.0; ui_max=1.0; > = 0.5;
uniform bool VelocityDebug = false;
uniform float Bloom < ui_type="slider"; ui_min=0.0; ui_max=1.0; ui_step=0.05; > = 0.0;
uniform float BloomThreshold < ui_type="slider"; ui_min=0.0; ui_max=1.0; > = 0.75;
uniform float BloomRadius < ui_type="slider"; ui_min=1.0; ui_max=20.0; > = 6.0;
uniform float CA < ui_type="slider"; ui_min=0.0; ui_max=3.0; ui_step=0.05; > = 0.0;
uniform float Vignette < ui_type="slider"; ui_min=0.0; ui_max=1.0; > = 0.0;
uniform float Exposure < ui_type="slider"; ui_min=-1.0; ui_max=1.0; > = 0.0;
uniform float Contrast < ui_type="slider"; ui_min=0.5; ui_max=1.5; > = 1.0;
uniform float Saturation < ui_type="slider"; ui_min=0.0; ui_max=2.0; > = 1.0;
uniform float Temperature < ui_type="slider"; ui_min=-1.0; ui_max=1.0; > = 0.0;
float2 motion(float2 uv){float2 v=tex2D(Vel,uv).rg;v.y*=FlipY?-1:1;return v;}
float3 scene(float2 uv){return tex2D(ReShade::BackBuffer,saturate(uv)).rgb;}
float4 PS(float4 pos:SV_Position,float2 uv:TEXCOORD):SV_Target{
 float3 col=scene(uv);float2 px=ReShade::PixelSize;
 if(VelocityReady && (EnableMB||VelocityDebug)){
 float2 v=motion(uv);
 if(VelocityDebug)return float4(saturate(float3(0.5+v*4,length(v)*8)),1);
 float2 delta=v*VectorScale*Shutter;
 float len=length(delta/px);delta*=min(1.0,MaxPixels/max(len,0.001));
 if(len>0.35){int n=Samples==0?16:24;float3 sum=col;float weight=1;
 [loop] for(int i=0;i<n;i++){float t=(float(i)+0.5)/float(n)-0.5;float2 p=saturate(uv+delta*t);float2 mv=motion(p);float w=lerp(1.0,exp(-length(mv-v)*32.0),Rejection);sum+=scene(p)*w;weight+=w;}col=sum/weight;}
 }
 if(Bloom>0){float3 glow=0;[unroll]for(int j=0;j<8;j++){float a=6.2831853*float(j)/8.0;float2 o=float2(cos(a),sin(a))*px*BloomRadius;float3 c=scene(uv+o);glow+=max(c-BloomThreshold,0.0);}col+=glow*(Bloom/8.0);}
 float2 radial=uv-0.5;float rad=length(radial);
 if(CA>0){float2 off=radial*px*CA*2;col.r+=scene(uv+off).r-scene(uv).r;col.b+=scene(uv-off).b-scene(uv).b;}
 col*=exp2(Exposure);col=(col-0.5)*Contrast+0.5;float lum=dot(col,float3(0.2126,0.7152,0.0722));col=lerp(lum.xxx,col,Saturation);col*=float3(1+Temperature*0.12,1,1-Temperature*0.12);col*=1-Vignette*smoothstep(0.25,0.7,rad);
 return float4(saturate(col),1);
}
technique LegionGraphicsLab < enabled=false; > { pass { VertexShader=PostProcessVS; PixelShader=PS; } }
