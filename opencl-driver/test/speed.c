#define CL_TARGET_OPENCL_VERSION 120
#define CL_SILENCE_DEPRECATION
#ifdef __APPLE__
#include <OpenCL/opencl.h>
#else
#include <CL/cl.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static cl_context c; static cl_command_queue q; static cl_device_id d; static cl_int e;
#define OK(x) do{cl_int r_=(x);if(r_){printf("ERR %d line %d\n",r_,__LINE__);return;}}while(0)
static int want(const char*n){extern char*sel;return !sel||strstr(n,sel);}
char*sel; static double budget=0.15;
static int cmp(const void*a,const void*b){double x=*(double*)a,y=*(double*)b;return x<y?-1:x>y;}
static cl_kernel mk(const char*src,const char*name,double*ct){double t=now();
 cl_program p=clCreateProgramWithSource(c,1,&src,0,&e);e=clBuildProgram(p,1,&d,"",0,0);
 if(e){char l[4000]={0};clGetProgramBuildInfo(p,d,CL_PROGRAM_BUILD_LOG,3999,l,0);printf("BUILD %s: %s\n",name,l);return 0;}
 cl_kernel k=clCreateKernel(p,name,&e);if(ct)*ct=now()-t;return e?0:k;}
static double run(cl_kernel k,int dim,const size_t*g,const size_t*l){double t[400];int n=0;
 for(int i=0;i<2;i++){e=clEnqueueNDRangeKernel(q,k,dim,0,g,l,0,0,0);if(e){printf("ENQ %d ",e);return -1;}e=clFinish(q);if(e){printf("FIN %d ",e);return -1;}}
 double s=now();while(n<400&&(n<5||now()-s<budget)){double a=now();clEnqueueNDRangeKernel(q,k,dim,0,g,l,0,0,0);clFinish(q);t[n++]=now()-a;}
 qsort(t,n,sizeof*t,cmp);return t[n/2];}
static void rep(const char*n,double v,const char*u){printf("%-34s %10.2f %s\n",n,v,u);fflush(stdout);}
static cl_mem buf(size_t s){void*z=calloc(1,s);cl_mem m=clCreateBuffer(c,CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR,s,z,&e);free(z);return m;}

static void cache(void){if(!want("cache"))return;
 cl_kernel k=mk("kernel void f(global const float4*p,uint mask,global float4*o){uint g=get_global_id(0);float4 s=0;uint b=g*61u;for(uint i=0;i<256;i++)s+=p[(b+i)&mask];o[g&1023]=s;}","f",0);if(!k)return;
 cl_mem o=buf(1<<20),m=buf(64<<20);size_t g=1<<19,l=128;clSetKernelArg(k,2,8,&o);clSetKernelArg(k,0,8,&m);
 for(int kb=16;kb<=65536;kb*=4){cl_uint mask=kb*64-1;clSetKernelArg(k,1,4,&mask);double t=run(k,1,&g,&l);char n[64];sprintf(n,"cache: read %d KB set",kb);rep(n,g*256.*16/t/1e9,"GB/s");}
 clReleaseMemObject(m);clReleaseMemObject(o);}
static void lat(void){if(!want("jobs"))return;
 cl_kernel k=mk("kernel void f(global uint*p){p[get_global_id(0)]+=1;}","f",0);if(!k)return;cl_mem m=buf(1<<20);clSetKernelArg(k,0,8,&m);size_t g=64,l=64;
 rep("jobs: one tiny job + wait",run(k,1,&g,&l)*1e6,"us");
 for(int r=0;r<2;r++){double a=now();for(int i=0;i<2000;i++)clEnqueueNDRangeKernel(q,k,1,0,&g,&l,0,0,0);clFinish(q);if(r)rep("jobs: 2000 tiny jobs, each",(now()-a)/2000*1e6,"us");}
 double a=now();cl_uint v;for(int i=0;i<500;i++){clEnqueueNDRangeKernel(q,k,1,0,&g,&l,0,0,0);clEnqueueReadBuffer(q,m,1,0,4,&v,0,0,0);}rep("jobs: tiny job + read result",(now()-a)/500*1e6,"us");
 cl_kernel h=mk("kernel void f(global const float*a,global float*b){int i=get_global_id(0);b[i]=a[i]*1.01f+1.f;}","f",0);cl_mem n=buf(1<<20);size_t G=1<<18;
 for(int r=0;r<2;r++){a=now();for(int i=0;i<400;i++){clSetKernelArg(h,0,8,i&1?&n:&m);clSetKernelArg(h,1,8,i&1?&m:&n);clEnqueueNDRangeKernel(q,h,1,0,&G,0,0,0,0);}clFinish(q);if(r)rep("jobs: chain of 1 MB steps, each",(now()-a)/400*1e6,"us");}
 cl_kernel w=mk("kernel void f(global float*b){float x=get_global_id(0);for(int i=0;i<2000;i++)x=x*1.0001f+0.5f;b[get_global_id(0)&1023]=x;}","f",0);clSetKernelArg(w,0,8,&n);
 double b1=run(w,1,&G,0),s=0;for(int i=0;i<12;i++){usleep(20000);a=now();clEnqueueNDRangeKernel(q,w,1,0,&G,0,0,0,0);clFinish(q);s+=now()-a;}
 rep("jobs: 2000-step job, GPU busy",b1*1e6,"us");rep("jobs: same job after 20 ms rest",s/12*1e6,"us");}
static void atom(void){if(!want("count"))return;
 const char*s="kernel void g(global uint*h,uint mask){uint x=get_global_id(0)*2654435761u;for(int i=0;i<16;i++){x^=x<<13;x^=x>>17;x^=x<<5;atomic_inc(h+(x&mask));}}"
 "kernel void L(global uint*h,uint mask,local uint*t){int l=get_local_id(0);t[l]=0;t[l+128]=0;barrier(CLK_LOCAL_MEM_FENCE);uint x=get_global_id(0)*2654435761u;for(int i=0;i<16;i++){x^=x<<13;x^=x>>17;x^=x<<5;atomic_inc(t+(x&255));}barrier(CLK_LOCAL_MEM_FENCE);h[l]=t[l]+t[l+128];}";
 cl_mem m=buf(16<<20);size_t g=1<<21,l=128;cl_kernel k=mk(s,"g",0);if(!k)return;clSetKernelArg(k,0,8,&m);cl_uint a=255;clSetKernelArg(k,1,4,&a);
 rep("count: shared, 256 bins",g*16./run(k,1,&g,&l)/1e9,"G/s");a=(1<<20)-1;clSetKernelArg(k,1,4,&a);rep("count: shared, 1M bins",g*16./run(k,1,&g,&l)/1e9,"G/s");
 k=mk(s,"L",0);if(!k)return;clSetKernelArg(k,0,8,&m);clSetKernelArg(k,1,4,&a);clSetKernelArg(k,2,1024,0);rep("count: per-group, 256 bins",g*16./run(k,1,&g,&l)/1e9,"G/s");}
static void math(void){if(!want("math"))return;
 static const char*f[][2]={{"mad","x*1.001f+0.1f"},{"divide","(x+1.1f)/(y+x*x+2.f)"},{"sqrt","sqrt(fabs(x)+1.f)"},{"native_sqrt","native_sqrt(fabs(x)+1.f)"},{"sin","sin(x)+y"},{"native_sin","native_sin(x)+y"},{"exp","exp(-fabs(x))+y"},{"native_exp","native_exp(-fabs(x))+y"},{"log","log(fabs(x)+1.5f)+y"},{"pow","pow(fabs(x)+0.5f,0.4545f)"},{"atan2","atan2(x+0.3f,y+0.1f)"},{"hypot","hypot(x,y+0.5f)"},{"fmod","fmod(x+3.3f,1.7f)+y"},{"floor","floor(x*7.f)*0.1f+y"},{"fma","fma(x,1.001f,y)"},{"normalize","normalize((float3)(x,y,1.f)).x+0.4f"},{"clamp+mix","mix(clamp(x+0.3f,0.f,1.f),y,0.3f)"},{"to uchar_sat","convert_float(convert_uchar_sat(x*90.f+9.f))*0.011f"},{"int divide","convert_float((convert_int(x*9000.f)+77)/(convert_int(y*50.f)+3))*0.0001f"}};
 cl_mem o=buf(1<<20);size_t g=1<<20;
 for(unsigned i=0;i<sizeof f/sizeof*f;i++){char s[1000],n[64];snprintf(s,1000,"kernel void f(global float*o){float x=get_global_id(0)*1e-6f+0.2f,y=get_global_id(1)*1e-3f+0.1f+x*0.5f;for(int i=0;i<128;i++){x=%s;}o[get_global_id(0)&65535]=x;}",f[i][1]);
  cl_kernel k=mk(s,"f",0);if(!k)continue;clSetKernelArg(k,0,8,&o);sprintf(n,"math: %s",f[i][0]);rep(n,g*128./run(k,1,&g,0)/1e9,"G/s");}}
static void img(void){if(!want("image")&&!want("pixels")&&!want("copy"))return;
 size_t W=4096,H=4096,g[2]={W,H},l[2]={16,16};cl_image_desc ds={0};ds.image_type=CL_MEM_OBJECT_IMAGE2D;ds.image_width=W;ds.image_height=H;
 cl_image_format F[2]={{CL_RGBA,CL_UNORM_INT8},{CL_R,CL_UNORM_INT8}};const char*fn[2]={"RGBA8","R8"};
 const char*s="constant sampler_t N=CLK_NORMALIZED_COORDS_FALSE|CLK_ADDRESS_CLAMP_TO_EDGE|CLK_FILTER_NEAREST;constant sampler_t B=CLK_NORMALIZED_COORDS_FALSE|CLK_ADDRESS_CLAMP_TO_EDGE|CLK_FILTER_LINEAR;"
 "kernel void cp(read_only image2d_t a,write_only image2d_t b){int2 p=(int2)(get_global_id(0),get_global_id(1));write_imagef(b,p,read_imagef(a,p));}"
 "kernel void n5(read_only image2d_t a,write_only image2d_t b){int2 p=(int2)(get_global_id(0),get_global_id(1));float4 s=0;for(int y=-2;y<=2;y++)for(int x=-2;x<=2;x++)s+=read_imagef(a,N,p+(int2)(x,y));write_imagef(b,p,s*0.04f);}"
 "kernel void l5(read_only image2d_t a,write_only image2d_t b){int2 p=(int2)(get_global_id(0),get_global_id(1));float4 s=0;for(int y=-2;y<=2;y++)for(int x=-2;x<=2;x++)s+=read_imagef(a,B,convert_float2(p)+(float2)(x+.3f,y+.3f));write_imagef(b,p,s*0.04f);}";
 const char*bs="kernel void b4(global const uchar4*a,global uchar4*b){int x=get_global_id(0),y=get_global_id(1),w=get_global_size(0),h=get_global_size(1);float4 s=0;for(int j=-2;j<=2;j++)for(int i=-2;i<=2;i++)s+=convert_float4(a[clamp(y+j,0,h-1)*w+clamp(x+i,0,w-1)]);b[y*w+x]=convert_uchar4_sat(s*0.04f);}"
 "kernel void b1(global const uchar*a,global uchar*b){int x=get_global_id(0),y=get_global_id(1),w=get_global_size(0),h=get_global_size(1);float s=0;for(int j=-2;j<=2;j++)for(int i=-2;i<=2;i++)s+=a[clamp(y+j,0,h-1)*w+clamp(x+i,0,w-1)];b[y*w+x]=convert_uchar_sat(s*0.04f);}"
 "kernel void c1(global const uchar*a,global uchar*b){int i=get_global_id(1)*get_global_size(0)+get_global_id(0);b[i]=a[i];}";
 char n[64];double P=W*H/1e9;
 for(int j=0;j<2;j++){cl_mem a=clCreateImage(c,CL_MEM_READ_WRITE,&F[j],&ds,0,&e);if(e){printf("IMG %d\n",e);continue;}cl_mem b=clCreateImage(c,CL_MEM_READ_WRITE,&F[j],&ds,0,&e);
  size_t bpp=j?1:4,z=W*H*bpp,o[3]={0},r[3]={W,H,1};unsigned char*h=malloc(z);for(size_t i=0;i<z;i++)h[i]=i*7;clEnqueueWriteImage(q,a,1,o,r,0,0,h,0,0,0);clFinish(q);
  const char*kn[3]={"cp","n5","l5"},*kd[3]={"copy","5x5 nearest","5x5 linear"};
  if(want("image"))for(int i=0;i<3;i++){cl_kernel k=mk(s,kn[i],0);if(!k)continue;clSetKernelArg(k,0,8,&a);clSetKernelArg(k,1,8,&b);sprintf(n,"image %s: %s",fn[j],kd[i]);rep(n,P/run(k,2,g,l),"Gpix/s");}
  if(want("copy")){double A,t[3]={1e9,1e9,1e9};for(int i=0;i<4;i++){A=now();clEnqueueWriteImage(q,a,1,o,r,0,0,h,0,0,0);clFinish(q);A=now()-A;if(A<t[0])t[0]=A;A=now();clEnqueueReadImage(q,b,1,o,r,0,0,h,0,0,0);A=now()-A;if(A<t[1])t[1]=A;
    size_t rp;A=now();void*p=clEnqueueMapImage(q,b,1,CL_MAP_READ,o,r,&rp,0,0,0,0,&e);if(p){memcpy(h,p,z);clEnqueueUnmapMemObject(q,b,p,0,0,0);}clFinish(q);A=now()-A;if(A<t[2])t[2]=A;}
   const char*x[3]={"program to image","image to program","open image and read"};for(int i=0;i<3;i++){sprintf(n,"copy %s: %s",fn[j],x[i]);rep(n,z/t[i]/1e9,"GB/s");}}
  free(h);clReleaseMemObject(a);clReleaseMemObject(b);}
 if(want("pixels")){cl_mem a=buf(W*H*4),b=buf(W*H*4);const char*kn[3]={"b4","b1","c1"},*kd[3]={"5x5 uchar4","5x5 uchar","copy uchar"};for(int i=0;i<3;i++){cl_kernel k=mk(bs,kn[i],0);if(!k)continue;clSetKernelArg(k,0,8,&a);clSetKernelArg(k,1,8,&b);sprintf(n,"pixels in buffer: %s",kd[i]);rep(n,P/run(k,2,g,l),"Gpix/s");}}}
int main(int n,char**v){if(n>1&&*v[1])sel=v[1];if(n>2)budget=atof(v[2]);cl_platform_id p[8];cl_uint np;clGetPlatformIDs(8,p,&np);for(cl_uint i=0;i<np&&!d;i++)clGetDeviceIDs(p[i],CL_DEVICE_TYPE_GPU,1,&d,0);if(!d){puts("no GPU");return 1;}
 char s[256];cl_uint u;clGetDeviceInfo(d,CL_DEVICE_NAME,256,s,0);clGetDeviceInfo(d,CL_DEVICE_MAX_COMPUTE_UNITS,4,&u,0);printf("%s, %u units\n",s,u);
 c=clCreateContext(0,1,&d,0,0,&e);q=clCreateCommandQueue(c,d,0,&e);cache();lat();atom();math();img();return 0;}
