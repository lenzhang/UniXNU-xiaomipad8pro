// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// Compile only the requested experiment. A refusal must name the affected case.
#if defined(TEST_tile)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                constant uint &flags [[buffer(2)]], uint lane [[thread_index_in_simdgroup]]) {
    simdgroup_float8x8 m;
    simdgroup_load(m, x, 13, ulong2(2,1), bool(flags&1));
    y[128+2*lane] = m.thread_elements()[0];
    y[129+2*lane] = m.thread_elements()[1];
    simdgroup_store(m, y, 11, ulong2(1,3), bool(flags&2));
}
#elif defined(TEST_half_mad)
kernel void run(device const half *x [[buffer(0)]], device half *y [[buffer(1)]]) {
    simdgroup_half8x8 a, b, c(half(0));
    simdgroup_load(a, x, 8);
    simdgroup_load(b, x+64, 8);
    simdgroup_multiply_accumulate(c,a,b,c);
    simdgroup_store(c, y, 8);
}
#elif defined(TEST_signed_window)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint i [[thread_position_in_grid]]) {
    int r=int(i/4)-1, c=int(i%4)-1;
    long offset=long(r)*4+c;
    float s=0;
    for (int a=0; a<3; ++a,offset+=4)
        for (int b=0; b<3; ++b)
            if (uint(r+a)<3 && uint(c+b)<4)
                s+=x[offset+b]*x[12+3*a+b];
    y[1+i]=s;
}
#elif defined(TEST_narrow6)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint row [[thread_position_in_grid]]) {
    device const uint *weights=(device const uint *)(x+68)+row*12;
    struct Counter { signed int value:5; };
    Counter counter={0};
    float sum=0;
    for (int i=0; i<32; ++i) {
        int step=counter.value;
        if (!row) {y[2+i]=step; y[35+i]=float(step<0);}
        for (int h=0; h<2; ++h) {
            uint j=(uint(step+16)&31)+32*h, bit=j*6, pos=bit/32;
            uint q=weights[pos]>>(bit%32);
            if (bit%32>26) q|=weights[pos+1]<<(32-bit%32);
            sum+=x[j]*(float(q&63)*x[64+row]+x[66+row]);
        }
        counter.value=step+1;
    }
    if (!row) y[34]=counter.value;
    y[row]=sum;
}
#elif defined(TEST_bitcast)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint i [[thread_position_in_grid]]) {
    float payload[8];
    for (uint k=0;k<8;k++) {
        uint u=as_type<uint>(x[k]);
        ((thread uint *)payload)[(k+i)&7]=(u+32767+((u>>16)&1))&0xffff0000;
    }
    y[i]=payload[2*i&7];
}
#elif defined(TEST_groups)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint group [[threadgroup_position_in_grid]]) {
    y[group*2]=group;
    y[group*2+1]=2*group+1;
}
#elif defined(TEST_complex64)
kernel void run(device const float2 *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint lane [[thread_position_in_grid]]) {
    float2 products[4];
    for (uint col=0; col<2; ++col)
        for (uint k=0;k<2;k++) {
            float2 a=x[2*lane+k], b=x[4+2*k+col];
            products[2*col+k]=float2(a.x*b.x-a.y*b.y,a.x*b.y+a.y*b.x);
        }
    thread float *components=(thread float *)products;
    for (uint j=0;j<2;j++)
        for (uint d=0;d<2;d++)
            y[4*d+2*lane+j]=components[4*j+d]+components[4*j+d+2];
}
#elif defined(TEST_extrema)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint l [[thread_index_in_simdgroup]]) {
    float lo=x[l], hi=x[l], sum=x[l];
    uint imin=l, imax=l;
    if (l<2) {
        float v=x[l+32];
        sum+=v;
        if (v<lo) {lo=v; imin=l+32;}
        if (v>hi) {hi=v; imax=l+32;}
    }
    for (ushort k=16;k;k>>=1) {
        float a=simd_shuffle_down(lo,k), b=simd_shuffle_down(hi,k);
        uint i=simd_shuffle_down(imin,k), j=simd_shuffle_down(imax,k);
        if (a<lo || (a==lo && i<imin)) {lo=a; imin=i;}
        if (b>hi || (b==hi && j<imax)) {hi=b; imax=j;}
    }
    float total=simd_sum(sum);
    if (!l) {y[0]=imin; y[1]=imax; y[2]=total;}
}
#elif defined(TEST_subgroups)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint i [[thread_position_in_grid]], uint l [[thread_index_in_simdgroup]]) {
    y[i]=l;
    y[i+77]=simd_sum(i);
}
#elif defined(TEST_precise)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]]) {
    y[0]=sin(x[0]); y[1]=sin(x[1]); y[2]=cos(x[1]); y[3]=tan(x[2]);
    y[4]=exp(x[2]); y[5]=exp10(x[5]); y[6]=sinh(x[2]); y[7]=cosh(x[2]);
    y[8]=acosh(x[4]); y[9]=fmod(x[2],x[3]); y[10]=sqrt(x[3]); y[11]=x[2]/x[3];
    y[12]=pow(x[3],x[5]); y[13]=pow(x[3],x[3]-2); y[14]=sinpi(x[5]);
    y[15]=cospi(x[5]); y[16]=tanpi(x[5]);
}
#elif defined(TEST_half3word)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint i [[thread_position_in_grid]]) {
    half3 v=half3(x[4*i]+3,x[4*i+1]+3,x[4*i+2]+3);
    uint pair=((thread uint *)&v)[0];
    half2 h=as_type<half2>(pair);
    y[3*i]=h.x; y[3*i+1]=h.y; y[3*i+2]=v.z;
}
#elif defined(TEST_constants)
constant int table[]={4,8,10,14};
struct Record { constant int *values; int add; };
constant Record records[]={{table,3},{table+2,7}};
constant int shift [[function_constant(0)]];
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint i [[thread_position_in_grid]]) {
    constant Record &r=records[i/2];
    y[i]=r.values[i%2]+r.add+shift;
}
#elif defined(TEST_sample)
struct Pair { array<texture2d<float>,2> textures [[id(0)]]; array<sampler,2> states [[id(2)]]; };
kernel void run(constant Pair &p [[buffer(0)]], device float4 *y [[buffer(1)]],
                uint i [[thread_position_in_grid]]) {
    auto states=p.states;
    y[i]=p.textures[i].sample(states[i], float2(.5));
}
#elif defined(TEST_stitch)
constant float increment [[function_constant(0)]];
[[stitchable]] float offset(float x) {return x+increment;}
[[stitchable]] float twice(float x) {return 2*x;}
[[visible]] float joined(float);
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint i [[thread_position_in_grid]]) {y[i]=joined(x[i]);}
#elif defined(TEST_private960)
kernel void run(device const float *x [[buffer(0)]], device float *y [[buffer(1)]],
                constant uint &n [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    uint words[240];
    for (uint k=0;k<n;k++) words[k]=i*241+k;
    uint errors=0;
    for (uint k=0;k<n;k++) {
        uint slot=(k*17+i)%n;
        errors+=words[slot]!=i*241+slot;
    }
    y[i]=errors;
}
#else
kernel void run(device float *x [[buffer(0)]], device float *y [[buffer(1)]],
                uint i [[thread_position_in_grid]]) {
#if defined(TEST_retire)
    y[i]=x[i]*x[i]+1;
#elif defined(TEST_surface_url)
    x[i]+=1;
#else
    y[i]=x[i];
#endif
}
#endif
