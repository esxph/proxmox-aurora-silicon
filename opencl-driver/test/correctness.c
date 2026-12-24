/* random chains of dependent kernels, copies, fills, reads, writes and maps, checked against the CPU */
#define CL_TARGET_OPENCL_VERSION 120
#ifdef __APPLE__
#include <OpenCL/opencl.h>
#else
#include <CL/cl.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
enum{B=4,M=1<<19};typedef unsigned u;static u rs=1;static u rnd(void){rs^=rs<<13;rs^=rs>>17;rs^=rs<<5;return rs;}
int main(int c_,char**v){double lim=c_>1?atof(v[1]):8;if(c_>2)rs=atoi(v[2]);unsigned skip=c_>3?strtoul(v[3],0,0):0;int chk=c_>4;cl_platform_id p[8];cl_uint np;cl_device_id d=0;cl_int e;clGetPlatformIDs(8,p,&np);for(cl_uint i=0;i<np&&!d;i++)clGetDeviceIDs(p[i],CL_DEVICE_TYPE_GPU,1,&d,0);
 cl_context c=clCreateContext(0,1,&d,0,0,&e);cl_command_queue Q[2]={clCreateCommandQueue(c,d,0,&e),clCreateCommandQueue(c,d,0,&e)},q=Q[0];int qi=0;long im=0,sw=0;
 cl_image_format F={CL_R,CL_UNSIGNED_INT32};cl_image_desc D={0};D.image_type=CL_MEM_OBJECT_IMAGE2D;D.image_width=1024;D.image_height=M/1024;cl_mem I=clCreateImage(c,CL_MEM_READ_WRITE,&F,&D,0,&e);if(e){printf("image %d\n",e);return 1;}
 const char*s="kernel void mv(global const uint*a,global uint*b,uint n,uint k){uint i=get_global_id(0);b[i]=a[(i+k)%n]*3u+i;}"
 "kernel void rev(global uint*a,uint n){uint i=get_global_id(0),j=n-1-i;uint x=a[i],y=a[j];a[i]=y+1u;a[j]=x^5u;}"
 "kernel void toi(global const uint*a,write_only image2d_t o){uint i=get_global_id(0);write_imageui(o,(int2)(i&1023,i>>10),(uint4)(a[i]^9u,0,0,0));}"
 "kernel void fri(read_only image2d_t s,global uint*b,global const uint*a){uint i=get_global_id(0);b[i]=read_imageui(s,(int2)(i&1023,i>>10)).x+a[i];}"
 "kernel void acc(global const uint*a,global uint*b,uint n){atomic_add(b+(get_global_id(0)&15),a[get_global_id(0)]);}";
 cl_program P=clCreateProgramWithSource(c,1,&s,0,&e);e=clBuildProgram(P,1,&d,"",0,0);cl_kernel mv=clCreateKernel(P,"mv",&e),rev=clCreateKernel(P,"rev",&e),acc=clCreateKernel(P,"acc",&e),toi=clCreateKernel(P,"toi",&e),fri=clCreateKernel(P,"fri",&e);if(e){printf("build %d\n",e);return 1;}
 u*h[B],*t=malloc(M*4);cl_mem m[B];long ops=0,bad=0,rounds=0;double t0=time(0);
 for(int i=0;i<B;i++)h[i]=malloc(M*4);
 while(time(0)-t0<lim){u n=(rnd()%4==0)?M:(64+rnd()%(rnd()%2?4096:M-64));n&=~1u;for(int i=0;i<B;i++){for(u j=0;j<n;j++)h[i][j]=rnd();m[i]=clCreateBuffer(c,CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR,n*4,h[i],&e);}
  int len=1+rnd()%150;for(int o=0;o<len;o++,ops++){int a=rnd()%B,b=(a+1+rnd()%(B-1))%B;u k=rnd()%n;size_t g=n;
   int kind=rnd()%20;if(kind<14&&(skip>>kind&1))kind=19;switch(kind){default:clSetKernelArg(mv,0,8,&m[a]);clSetKernelArg(mv,1,8,&m[b]);clSetKernelArg(mv,2,4,&n);clSetKernelArg(mv,3,4,&k);e=clEnqueueNDRangeKernel(q,mv,1,0,&g,0,0,0,0);for(u i=0;i<n;i++)h[b][i]=h[a][(i+k)%n]*3u+i;break;
   case 0:case 1:case 2:g=n/2;clSetKernelArg(rev,0,8,&m[a]);clSetKernelArg(rev,1,4,&n);e=clEnqueueNDRangeKernel(q,rev,1,0,&g,0,0,0,0);for(u i=0;i<n/2;i++){u x=h[a][i],y=h[a][n-1-i];h[a][i]=y+1;h[a][n-1-i]=x^5;}break;
   case 3:case 4:clSetKernelArg(acc,0,8,&m[a]);clSetKernelArg(acc,1,8,&m[b]);clSetKernelArg(acc,2,4,&n);e=clEnqueueNDRangeKernel(q,acc,1,0,&g,0,0,0,0);for(u i=0;i<n;i++)h[b][i&15]+=h[a][i];break;
   case 5:e=clEnqueueCopyBuffer(q,m[a],m[b],0,0,n*4,0,0,0);memcpy(h[b],h[a],n*4);break;
   case 6:e=clEnqueueFillBuffer(q,m[a],&k,4,0,n*4,0,0,0);for(u i=0;i<n;i++)h[a][i]=k;break;
   case 7:for(u i=0;i<n/2;i++)t[i]=rnd();memcpy(h[a]+n/4,t,n/2*4);e=clEnqueueWriteBuffer(q,m[a],1,n/4*4,n/2*4,t,0,0,0);break;
   case 8:e=clEnqueueReadBuffer(q,m[a],1,0,n*4,t,0,0,0);if(memcmp(t,h[a],n*4))bad++;break;
   case 9:{u*x=clEnqueueMapBuffer(q,m[a],1,CL_MAP_READ|CL_MAP_WRITE,0,n*4,0,0,0,&e);if(memcmp(x,h[a],n*4))bad++;x[k]=h[a][k]=o;clEnqueueUnmapMemObject(q,m[a],x,0,0,0);}break;
   case 10:e=clFlush(q);break;
   case 11:case 12:{int z=(b+1)%B;if(z==a)z=(z+1)%B;if(z==b)z=(z+1)%B;if(z==a)z=(z+1)%B;clSetKernelArg(toi,0,8,&m[a]);clSetKernelArg(toi,1,8,&I);clEnqueueNDRangeKernel(q,toi,1,0,&g,0,0,0,0);
     clSetKernelArg(fri,0,8,&I);clSetKernelArg(fri,1,8,&m[b]);clSetKernelArg(fri,2,8,&m[z]);e=clEnqueueNDRangeKernel(q,fri,1,0,&g,0,0,0,0);for(u i=0;i<n;i++)h[b][i]=(h[a][i]^9u)+h[z][i];im++;}break;
   case 13:{cl_event v;clEnqueueMarkerWithWaitList(q,0,0,&v);clFlush(q);qi^=1;q=Q[qi];e=clEnqueueBarrierWithWaitList(q,1,&v,0);clReleaseEvent(v);sw++;}break;}
   if(e){printf("error %d\n",e);return 1;}
   if(chk){clFinish(q);for(int i=0;i<B;i++){clEnqueueReadBuffer(q,m[i],1,0,n*4,t,0,0,0);if(memcmp(t,h[i],n*4)){printf("first wrong after op kind %d, n=%u\n",kind,n);return 1;}}}}
  for(int i=0;i<B;i++){e=clEnqueueReadBuffer(q,m[i],1,0,n*4,t,0,0,0);if(e||memcmp(t,h[i],n*4))bad++;clReleaseMemObject(m[i]);}rounds++;}
 printf("%ld rounds, %ld operations (%ld with images, %ld queue changes), %ld WRONG\n",rounds,ops,im,sw,bad);return bad!=0;}
