/* accuracy in ulp of OpenCL float functions against double on the CPU */
#define CL_TARGET_OPENCL_VERSION 120
#ifdef __APPLE__
#include <OpenCL/opencl.h>
#else
#include <CL/cl.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static double ulp(float g,double r){if(isnan(r))return isnan(g)?0:1e9;if(fabs(r)<ldexp(1,-126)&&g==0)return 0;float f=(float)r;if(isinf(f))return isinf(g)&&(g>0)==(f>0)?0:1e9;if(isnan(g)||isinf(g))return 1e9;int e;frexp(r==0?1e-45:r,&e);if(e<-125)e=-125;return fabs((double)g-r)/ldexp(1,e-24);}
#define F(n) static double r_##n(double x){return n(x);}
F(sin)F(cos)F(tan)F(exp)F(log)F(exp2)F(log2)
int main(void){cl_platform_id p[8];cl_uint np;cl_device_id d=0;cl_int e;clGetPlatformIDs(8,p,&np);for(cl_uint i=0;i<np&&!d;i++)clGetDeviceIDs(p[i],CL_DEVICE_TYPE_GPU,1,&d,0);
 cl_context c=clCreateContext(0,1,&d,0,0,&e);cl_command_queue q=clCreateCommandQueue(c,d,0,&e);
 struct{const char*n;double(*f)(double);double lim;}T[]={{"sin",r_sin,4},{"native_sin",r_sin,0},{"cos",r_cos,4},{"native_cos",r_cos,0},{"tan",r_tan,5},{"exp",r_exp,3},{"native_exp",r_exp,0},{"log",r_log,3},{"native_log",r_log,0},{"exp2",r_exp2,3},{"log2",r_log2,3}};
 size_t N=1<<22;cl_mem m=clCreateBuffer(c,CL_MEM_READ_WRITE,N*4,0,&e);float*o=malloc(N*4);
 struct{const char*n;unsigned lo,hi;}R[]={{"|x|<=pi",0x00800000,0x40490fdb},{"pi..1000",0x40490fdb,0x447a0000},{"1000..4M",0x447a0000,0x4a800000},{"4M..max",0x4a800000,0x7f7fffff}};
 for(unsigned t=0;t<sizeof T/sizeof*T;t++){char s[600];sprintf(s,"kernel void f(global float*o,uint lo,ulong span){ulong g=get_global_id(0);uint b=lo+(uint)((g>>1)*span/%zu);o[g]=%s(as_float(b|(uint)((g&1)<<31)));}",N/2,T[t].n);const char*sp=s;
  cl_program P=clCreateProgramWithSource(c,1,&sp,0,&e);clBuildProgram(P,1,&d,"",0,0);cl_kernel k=clCreateKernel(P,"f",&e);if(e){printf("%s build %d\n",T[t].n,e);continue;}printf("%-11s limit %g ulp:",T[t].n,T[t].lim);
  for(int r=0;r<4;r++){cl_ulong span=R[r].hi-R[r].lo;clSetKernelArg(k,0,8,&m);clSetKernelArg(k,1,4,&R[r].lo);clSetKernelArg(k,2,8,&span);clEnqueueNDRangeKernel(q,k,1,0,&N,0,0,0,0);clEnqueueReadBuffer(q,m,1,0,N*4,o,0,0,0);
   double w=0;float wx=0;for(size_t g=0;g<N;g++){unsigned b=R[r].lo+(unsigned)((g>>1)*span/(N/2))|(unsigned)((g&1)<<31);float x;memcpy(&x,&b,4);double u=ulp(o[g],T[t].f(x));if(u>w){w=u;wx=x;}}printf("  %s %.4g",R[r].n,w);}puts("");}
 return 0;}
