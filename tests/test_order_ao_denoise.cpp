// SPDX-License-Identifier: GPL-2.0-or-later
// CPU compilation of the production GLSL kernel and tile-coordinate contract.
// This proves identical CPU reads/arithmetic, not driver/GPU floating-point output.
#include "video_core/renderer_vulkan/order_ao_denoise_options.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

struct ivec2 {
    int x,y;
    explicit ivec2(int a):x(a),y(a){}
    ivec2(int a,int b):x(a),y(b){}
    bool operator==(const ivec2&) const=default;
};
ivec2 operator+(ivec2 a,ivec2 b){return {a.x+b.x,a.y+b.y};}
ivec2 operator-(ivec2 a,ivec2 b){return {a.x-b.x,a.y-b.y};}
ivec2 operator-(ivec2 a,int b){return a-ivec2(b);}
ivec2 operator*(ivec2 a,int b){return {a.x*b,a.y*b};}
ivec2 clamp(ivec2 a,ivec2 lo,ivec2 hi){return {std::clamp(a.x,lo.x,hi.x),std::clamp(a.y,lo.y,hi.y)};}
struct vec2 {
    float x,y;
    vec2(float a,float b):x(a),y(b){}
    explicit vec2(ivec2 a):x(float(a.x)),y(float(a.y)){}
};
vec2 operator+(vec2 a,float b){return {a.x+b,a.y+b};}
vec2 operator+(vec2 a,vec2 b){return {a.x+b.x,a.y+b.y};}
vec2 operator/(vec2 a,vec2 b){return {a.x/b.x,a.y/b.y};}
vec2 operator*(vec2 a,vec2 b){return {a.x*b.x,a.y*b.y};}
struct vec3 {float x=0,y=0,z=0;};
vec3 operator+(vec3 a,vec3 b){return {a.x+b.x,a.y+b.y,a.z+b.z};}
vec3 operator-(vec3 a,vec3 b){return {a.x-b.x,a.y-b.y,a.z-b.z};}
vec3 operator*(vec3 a,float b){return {a.x*b,a.y*b,a.z*b};}
float dot(vec3 a,vec3 b){return (a.x*b.x+a.y*b.y)+a.z*b.z;}
vec3 normalize(vec3 a){return a*(1.0f/std::sqrt(dot(a,a)));}
using std::abs; using std::exp; using std::pow; using std::max;

ivec2 size(1), tile_origin(0);
unsigned mip=1;
float power=4;
vec2 ndc_to_view(-1.088f,0.453f);
std::array<vec3,3> rotation;
std::vector<float> depths,occlusion;
std::vector<vec3> normals;
uint64_t normal_reads=0,depth_reads=0,ao_reads=0;
size_t Index(ivec2 p){
    assert(p.x>=0 && p.y>=0 && p.x<size.x && p.y<size.y);
    return size_t(p.y)*size.x+p.x;
}
float Depth(ivec2 p){++depth_reads;return depths[Index(p)];}
float Ao(ivec2 p){++ao_reads;return occlusion[Index(p)];}
vec3 ViewNormal(ivec2 p){
    ++normal_reads;
    const auto a=normals[Index(p)];
    const vec3 n{a.x*2.0f-1.0f,a.y*2.0f-1.0f,a.z*2.0f-1.0f};
    return normalize(rotation[0]*n.x+rotation[1]*n.y+rotation[2]*n.z);
}
vec3 ViewPosition(vec2 p,float z){
    const auto ndc=p/vec2(size)*vec2(2.0f,-2.0f)+vec2(-1.0f,1.0f);
    return {ndc.x*ndc_to_view.x*z,ndc.y*ndc_to_view.y*z,z};
}
#define ORDER_DENOISE_FUNCTION TextureDenoise
#define ORDER_DENOISE_DEPTH(p) Depth(p)
#define ORDER_DENOISE_NORMAL(p) ViewNormal(p)
#define ORDER_DENOISE_AO(p) Ao(p)
#include "video_core/host_shaders/order_ao_denoise_kernel.glsl"
#undef ORDER_DENOISE_FUNCTION
#undef ORDER_DENOISE_DEPTH
#undef ORDER_DENOISE_NORMAL
#undef ORDER_DENOISE_AO
#include "video_core/host_shaders/order_ao_denoise_tile.glsl"

struct Cell {float depth=0,ao=0;vec3 normal;ivec2 source=ivec2(-1);bool filled=false;};
std::array<Cell,256> tile;
const Cell& ReadTile(ivec2 p){
    const int at=OrderDenoiseTileIndex(p,tile_origin);
    assert(at>=0 && at<int(tile.size()) && tile[at].filled && tile[at].source==p);
    return tile[at];
}
#define ORDER_DENOISE_FUNCTION SharedDenoise
#define ORDER_DENOISE_DEPTH(p) ReadTile(p).depth
#define ORDER_DENOISE_NORMAL(p) ReadTile(p).normal
#define ORDER_DENOISE_AO(p) ReadTile(p).ao
#include "video_core/host_shaders/order_ao_denoise_kernel.glsl"
#undef ORDER_DENOISE_FUNCTION
#undef ORDER_DENOISE_DEPTH
#undef ORDER_DENOISE_NORMAL
#undef ORDER_DENOISE_AO

uint32_t random_state=0x18865080;
float Random(){random_state^=random_state<<13;random_state^=random_state>>17;
    random_state^=random_state<<5;return float(random_state&65535)/65535.0f;}

int main(){
    using namespace Vulkan::AoDenoise;
    static_assert(SharedBytes==5120);
    static_assert(!Requested("") && !Requested("0") && !Requested("2") && !Requested("true") && Requested("1"));
    assert(Eligible(true,true,0,1,1) && Eligible(true,true,1,0,2));
    assert(!Eligible(true,true,2,3,1) && !Eligible(true,true,0,1,3)); // sun/unknown stride stay original
    assert(!Eligible(false,true,0,1,1) && !Eligible(true,false,0,1,1));
    uint64_t samples=0,nonfinite=0,bit_differences=0,r8_differences=0;
    float maximum_error=0;
    uint64_t baseline_reads=0,tile_reads=0;
    const std::array<ivec2,10> sizes{ivec2(1,1),ivec2(2,3),ivec2(7,7),ivec2(8,8),ivec2(9,13),
        ivec2(16,17),ivec2(31,5),ivec2(63,33),ivec2(73,61),ivec2(127,65)};
    for(const auto extent:sizes) for(unsigned pattern=0;pattern<5;++pattern){
        size=extent;
        const auto count=size_t(size.x)*size.y;
        depths.resize(count);normals.resize(count);occlusion.resize(count);
        const float angle=float(pattern)*0.31f;
        rotation={vec3{std::cos(angle),0,std::sin(angle)},vec3{0,1,0},vec3{-std::sin(angle),0,std::cos(angle)}};
        for(int y=0;y<size.y;++y) for(int x=0;x<size.x;++x){
            const auto at=Index({x,y});
            depths[at]=pattern==0 ? 4.0f : pattern==1 ? (x<size.x/2 ? 1.0f : 700.0f) :
                pattern==2 ? 0.001f+Random()*0.01f : 0.1f+Random()*80.0f;
            const auto n=normalize(vec3{Random()-0.5f,Random()-0.5f,0.1f+Random()});
            const auto encode=[](float value){return std::round((value*0.5f+0.5f)*1023.0f)/1023.0f;};
            normals[at]=pattern==4 && x%3==0 ? vec3{0.5f,0.5f,0.5f} :
                vec3{encode(n.x),encode(n.y),encode(n.z)};
            occlusion[at]=pattern==0 ? 1.0f : float(unsigned(Random()*255.0f))/255.0f;
        }
        for(unsigned step:{1u,2u}) for(float sharpness:{0.0f,4.0f,8.0f,16.0f}){
            mip=step;power=sharpness;
            normal_reads=depth_reads=ao_reads=0;
            std::vector<float> expected(count);
            for(int y=0;y<size.y;++y) for(int x=0;x<size.x;++x) expected[Index({x,y})]=TextureDenoise({x,y});
            baseline_reads+=normal_reads+depth_reads+ao_reads;
            normal_reads=depth_reads=ao_reads=0;
            for(int gy=0;gy<(size.y+7)/8;++gy) for(int gx=0;gx<(size.x+7)/8;++gx){
                tile={};
                tile_origin=OrderDenoiseOrigin({gx,gy},int(step));
                const int side=OrderDenoiseSide(int(step));
                // All64 lanes participate before any partial-edge invocation returns.
                for(int lane=0;lane<64;++lane) for(int i=lane;i<side*side;i+=64){
                    const auto q=OrderDenoiseLoadPixel(tile_origin,i,side,size-1);
                    const int slot=(i/side)*OrderDenoiseMaxSide+i%side;
                    assert(slot>=0 && slot<256 && !tile[slot].filled);
                    tile[slot]={Depth(q),Ao(q),ViewNormal(q),q,true};
                }
                for(int ly=0;ly<8;++ly) for(int lx=0;lx<8;++lx){
                    const ivec2 p{gx*8+lx,gy*8+ly};
                    if(p.x>=size.x || p.y>=size.y) continue;
                    const float a=expected[Index(p)], b=SharedDenoise(p);
                    ++samples;
                    if(!std::isfinite(a) || !std::isfinite(b)){
                        assert(std::isnan(a)==std::isnan(b) && std::isinf(a)==std::isinf(b));
                        ++nonfinite;continue;
                    }
                    bit_differences+=std::bit_cast<uint32_t>(a)!=std::bit_cast<uint32_t>(b);
                    maximum_error=std::max(maximum_error,std::abs(a-b));
                    r8_differences+=std::lround(std::clamp(a,0.0f,1.0f)*255.0f)!=
                                    std::lround(std::clamp(b,0.0f,1.0f)*255.0f);
                }
            }
            tile_reads+=normal_reads+depth_reads+ao_reads;
        }
    }
    std::printf("AO denoise CPU: samples=%llu nonfinite=%llu bit_differences=%llu max_abs=%g r8_differences=%llu texture_reads=%llu tiled_reads=%llu GPU_execution=0\n",
        (unsigned long long)samples,(unsigned long long)nonfinite,(unsigned long long)bit_differences,
        maximum_error,(unsigned long long)r8_differences,(unsigned long long)baseline_reads,
        (unsigned long long)tile_reads);
    assert(samples>100000 && bit_differences==0 && r8_differences==0 && maximum_error==0.0f);
}
