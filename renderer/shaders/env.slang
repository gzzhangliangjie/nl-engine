// M-IBL1+效果对齐：官方 glTF-Sample-Renderer PMREM 全链 1:1 移植（2026-11-28）。
// 参考：gtsr-ref/_ref_ibl_sampler.js（编排参数）+ _ref_ibl_filtering.frag（卷积
// 公式）。cube 用 3×2 atlas 等价实现（每面 256²，atlas 1536×512）——face 映射
// 为自洽成对函数（写入↔读取严格互逆），官方 GL face 约定不搬（其 y 翻转内嵌
// 于其管线前端，效果无关）。
//
// 官方链（ibl_sampler.js 实锤参数）：
//   1. panorama→cube 256²/面（bilinear）→ generateMipmap（box 降采样全链）
//   2. GGX PMREM：目标 mip l=0..5，roughness=l/(mipCount-1)=l/4；N=1024
//      Hammersley；样本 lod = 0.5·log2(6·W²/(N·pdf))（computeLod，W=256，
//      pdf=GGX D(alpha)/4 含 Jacobian）；归一 = Σ(L·NdotL)/ΣNdotL；
//      roughness==0 → lod=u_lodBias(0)（官方防 mip0 过糊特判）
//   3. Lambertian：目标 256²/面单 mip；N=2048 cosine 采样；样本 lod=computeLod
//      （防火萤，官方注释）；Σcolor/N（cosine 加权与 pdf 约分抵消，官方同式）
//   4. BRDF LUT：1024²，N=512（官方 JS u_sampleCount=512，公式已对齐）
//   5. 运行时（ibl.glsl）：specular lod = roughness·(mipCount-1) = roughness·4；
//      diffuse 直接采 lambertian mip0
// mipCount=5：ibl_sampler.js `mipmapLevels = log2(256)+1-4 = 5`，官方
// `environment.mipCount` 即此值，采样端 u_MipCount-1=4。
//
// 四 compute 入口（per-entry 死剥离，t1/t5 先例；t0 双声明同现有文件结构）：
//   csPanoramaToCube  equirect(bilinear) → atlas mip0（6 面，tid→face 映射）
//   csCubeDownsample  atlas mip l-1 --box 2×2(SRV Load)--> mip l（generateMipmap 等价）
//   csIblPrefilterGgx atlas(全链 SRV) → ggxAtlas mip l（官方卷积全式）
//   csIblLambertian   atlas → lambertAtlas mip0（官方 cosine N=2048）
//   csIblBrdfLut      保留（公式已抄官方，N 改 512）
// Registers（§2.5 SPIR-V 平移 b→256）：
//   csPanoramaToCube: t0 equirect s0 b0 u0 atlasMip0
//   csCubeDownsample: t0 atlas b0 u0 atlasMipL
//   csIblPrefilterGgx: t0 atlas s0 b0 u0 ggxAtlasMipL
//   csIblLambertian:  t0 atlas s0 b0 u0 lambertAtlasMip0
//   csIblBrdfLut:     b0 u0
//   vsEnvBg/psEnvBg:  b2 t0 equirect s0（不变）

#include "gbuffer_common.slangh"
#include "colorspace.slangh"  // M-CS1：色彩空间单源函数库

// ---- 资源声明（文件级；per-entry 死剥离）----

// csPanoramaToCube：equirect 源（bilinear，官方 texture(u_panorama) 同口径）
Texture2D<float4>     g_panSource  : register(t0);
// 其余 compute：atlas 源（GGX/Lambertian 卷积 + downsample 读）
Texture2D<float4>     g_cubeSource : register(t0);
// psEnvBg：equirect 背景（t0）+ 预滤波 atlas（t6，A1：官方背景取 GGX 链 lod 2.4）
Texture2D<float4>     g_bgEquirect : register(t0);
Texture2D<float4>     g_bgPrefilter : register(t6);

SamplerState          g_panSampler : register(s0);
SamplerState          g_cubeSampler : register(s0);
SamplerState          g_bgSampler : register(s0);

RWTexture2D<float4>   g_panTarget  : register(u0);   // csPanoramaToCube：atlas mip0
RWTexture2D<float4>   g_dsTarget   : register(u0);   // csCubeDownsample：atlas mip l
RWTexture2D<float4>   g_ggxTarget  : register(u0);   // csIblPrefilterGgx：ggx atlas mip l
RWTexture2D<float4>   g_lamTarget  : register(u0);   // csIblLambertian：lambert atlas mip0
RWTexture2D<float4>   g_lutTarget : register(u0);    // csIblBrdfLut(.rg) + csIblCharlieLut(.b)
                                                    //（2026-11-27 实锤：u1 版 DXIL
                                                    // createHandle index=1 与 NVRHI
                                                    // DX12 descriptor table 错位，
                                                    // dispatch 静默不写；u0 与 pf 同构）

// M-TM1: csTxMip — 透射 resolve 缓冲（1024² RGBA8）box 2×2 降采样，
// 等价官方 gl.generateMipmap（renderer.js:1223）。复用 t0/u0/b0 组合：各
// compute 入口独立 PSO、per-entry 死剥离，与 csCubeDownsample 严格同构。
Texture2D<float4>     g_txMipSrc  : register(t0);
RWTexture2D<float4>   g_txMipDst  : register(u0);
cbuffer TxMipCB : register(b0)
{
    float4 g_txMipRect;   // xy = 源 mip 尺寸, zw = 目标 mip 尺寸
};

// ---- 公共常量 ----

static const float kPiEnv = 3.1415926535897932384626433832795f;
// atlas 布局：3×2 面，每面 kCubeFace²（官方 textureSize=256）
static const float kCubeFaceF = 256.0f;
static const uint  kCubeFace  = 256u;

// ---- cube-atlas 成对映射（自洽：写入↔读取严格互逆；+Y up 与 equirect 一致）----
// face 布局：face i → 列 i%3、行 i/3。
//   写 atlasToDir(face, u, v∈[-1,1])：
//     f0(+X) d=( 1, v,-u)  f1(-X) d=(-1, v, u)
//     f2(+Y) d=( u, 1, v)  f3(-Y) d=( u,-1,-v)
//     f4(+Z) d=( u, v, 1)  f5(-Z) d=(-u, v,-1)
uint cubeFaceOf(float3 d)
{
    const float ax = abs(d.x), ay = abs(d.y), az = abs(d.z);
    if (ax >= ay && ax >= az) return d.x > 0.0f ? 0u : 1u;
    if (ay >= az)             return d.y > 0.0f ? 2u : 3u;
    return d.z > 0.0f ? 4u : 5u;
}

// 读：方向 → atlas uv（SampleLevel 用；face 边缘 bilinear 跨面渗色 ≤0.5 texel，
// 接受——若对拍暴露接缝再补 gutter）
float2 dirToCubeAtlasUv(float3 d)
{
    const float ax = abs(d.x), ay = abs(d.y), az = abs(d.z);
    float2 uv;
    uint face;
    if (ax >= ay && ax >= az) {
        face = d.x > 0.0f ? 0u : 1u;
        uv = (d.x > 0.0f) ? float2(-d.z, d.y) : float2(d.z, d.y);
        uv /= ax;   // A22 同款修复：除 |主轴|，负轴面原被 180° 旋转读取
    } else if (ay >= az) {
        face = d.y > 0.0f ? 2u : 3u;
        uv = (d.y > 0.0f) ? float2(d.x, d.z) : float2(d.x, -d.z);
        uv /= ay;
    } else {
        face = d.z > 0.0f ? 4u : 5u;
        uv = (d.z > 0.0f) ? float2(d.x, d.y) : float2(-d.x, d.y);
        uv /= az;
    }
    const uint col = face % 3u, row = face / 3u;
    return float2((float(col) + saturate(uv.x * 0.5f + 0.5f)) / 3.0f,
                  (float(row) + saturate(uv.y * 0.5f + 0.5f)) / 2.0f);
}

// cube-atlas trilinear 采样——面内 clamped 手写双线性（硬件 cube 滤波等价）。
// 2026-11-28 勘误：原 SampleLevel+atlas uv 在高 lod（face 缩到 1~4px）双线性
// 跨 face 边界渗邻面内容——真实 cubemap 硬件滤波按方向跨面连续，而 atlas 的
// 「邻面」是无关图块 → 球面块状伪影 + 天际白带硬边。官方 GL 链路 =
// generateMipmap 每面独立 box（我们的 csCubeDownsample 已等价）+
// textureLod(samplerCube) 硬件 bilinear（面内 4 tap、边缘面内 clamp）——
// 本函数逐项等价实现，接缝行为与官方一致。
float3 bilinearCubeMip(Texture2D<float4> tex, uint face, float2 uv01, uint mip)
{
    const uint fsize = kCubeFace >> mip;
    const float2 px = uv01 * float(fsize) - 0.5f;
    const int2 i0 = int2(floor(px));
    const float2 t = px - float2(i0);
    const int x0 = int((face % 3u) * fsize), y0 = int((face / 3u) * fsize);
    const int xc = clamp(i0.x, 0, int(fsize) - 1);
    const int yc = clamp(i0.y, 0, int(fsize) - 1);
    const int xs = clamp(i0.x + 1, 0, int(fsize) - 1);
    const int ys = clamp(i0.y + 1, 0, int(fsize) - 1);
    const float3 c00 = tex.Load(uint3(x0 + xc, y0 + yc, mip)).rgb;
    const float3 c10 = tex.Load(uint3(x0 + xs, y0 + yc, mip)).rgb;
    const float3 c01 = tex.Load(uint3(x0 + xc, y0 + ys, mip)).rgb;
    const float3 c11 = tex.Load(uint3(x0 + xs, y0 + ys, mip)).rgb;
    return lerp(lerp(c00, c10, t.x), lerp(c01, c11, t.x), t.y);
}

float3 sampleCubeAtlas(Texture2D<float4> tex, float3 dir, float lod)
{
    const float ax = abs(dir.x), ay = abs(dir.y), az = abs(dir.z);
    float2 uv;
    uint face;
    // 官方硬件 cube sampler 同款透视除法（s_t/s_c, s_p/s_c）——2026-11-28 实锤：
    // 此前 d.xy 直用缺主轴除法 → face 边缘采样错位 → IBL 全链系统性偏差。
    if (ax >= ay && ax >= az) {
        face = dir.x > 0.0f ? 0u : 1u;
        uv = (dir.x > 0.0f) ? float2(-dir.z, dir.y) : float2(dir.z, dir.y);
        uv /= ax;   // A22 破案（2026-12-13）：必须除 |主轴|。原除带符号分量，
    } else if (ay >= az) {   // 负轴面(1/3/5) u/v 双翻 = 整面 180° 旋转读取——
        face = dir.y > 0.0f ? 2u : 3u;   // pf-mip0 vs cube-mip0 逐面变换检验实锤
        uv = (dir.y > 0.0f) ? float2(dir.x, dir.z) : float2(dir.x, -dir.z);   //（face1/3/5 rot180 RMS≤0.007，face0/2/4 直拷）。负轴面读错
        uv /= ay;   // 半个球 → GGX 预滤波结构污染 → 背景底带 +10。
    } else {
        face = dir.z > 0.0f ? 4u : 5u;
        uv = (dir.z > 0.0f) ? float2(dir.x, dir.y) : float2(-dir.x, dir.y);
        uv /= az;
    }
    const float2 uv01 = saturate(uv * 0.5f + 0.5f);
    const float lodC = clamp(lod, 0.0f, 8.0f);
    const float lf = floor(lodC);
    const uint l0 = uint(lf);
    const float3 c0 = bilinearCubeMip(tex, face, uv01, l0);
    const float3 c1 = bilinearCubeMip(tex, face, uv01, min(l0 + 1u, 8u));
    return lerp(c0, c1, lodC - lf);
}

// ---- equirect 采样（panorama 源 + 背景；水平环绕 + 极区 clamp）----
// atan2(0,0)=NaN 防御（2026-11-28 model.slang 黑散点同款根因）。
float3 sampleEquirect(Texture2D<float4> tex, SamplerState smp, float3 dir)
{
    const float z = (abs(dir.x) < 1e-9f && abs(dir.z) < 1e-9f) ? 1e-8f : dir.z;
    // u：官方 dirToUV 同式 atan2(dir.z, dir.x)——2026-11-28 实锤修复：此前
    // atan2(dir.x, z) 参数序反 = 全环境水平镜像（高光/背景/镜面反射内容全
    // 左右颠倒，官方楼左我方楼右；三证据闭环见当班会话）。v 保持我方上传
    // 朝向口径（bg 直立实证，官方 GL 上传翻转对冲，不等价改写）。
    const float2 uv = float2(
        atan2(z, dir.x) / (2.0f * kPiEnv) + 0.5f,
        0.5f - asin(clamp(dir.y, -1.0f, 1.0f)) / kPiEnv);
    return tex.SampleLevel(smp, uv, 0.0f).rgb;
}

// ---- Hammersley（官方 radicalInverse_VdC 逐位照抄；替代旧 pcg 随机序列）----
float radicalInverseVdC(uint bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10f;
}
float2 hammersley2d(uint i, uint n)
{
    return float2(float(i) / float(n), radicalInverseVdC(i));
}

// ---- 官方 TBN（ibl_filtering.frag generateTBN：bitangent=+Y，极区换 ±Z）----
void generateTBN(float3 n, out float3 tangent, out float3 bitangent)
{
    bitangent = float3(0.0f, 1.0f, 0.0f);
    const float ndotUp = dot(n, float3(0.0f, 1.0f, 0.0f));
    if (1.0f - abs(ndotUp) <= 1e-7f)
        bitangent = (ndotUp > 0.0f) ? float3(0.0f, 0.0f, 1.0f) : float3(0.0f, 0.0f, -1.0f);
    tangent = normalize(cross(bitangent, n));
    bitangent = cross(n, tangent);
}

// ---- csPanoramaToCube ----
// equirect → atlas mip0。官方 panorama_to_cubemap.frag：bilinear texture(u_panorama)
// （MIRRORED_REPEAT wrap 官方；我们 sampleEquirect 手动环绕等价）。

cbuffer PanCB : register(b0)
{
    float2 g_panSize;      // atlas mip0 尺寸（1536×512，float 载体）
    float  g_panSpare1;
    float  g_panSpare2;
}

[numthreads(8, 8, 1)]
void csPanoramaToCube(uint3 tid : SV_DispatchThreadID)
{
    const uint2 size = uint2(g_panSize.xy);
    if (tid.x >= size.x || tid.y >= size.y) return;

    const uint face = tid.x / kCubeFace + 3u * (tid.y / kCubeFace);
    const float2 fc = (float2(tid.x % kCubeFace, tid.y % kCubeFace) + 0.5f) / kCubeFaceF;
    const float2 uvc = fc * 2.0f - 1.0f;
    float3 d;
    if      (face == 0u) d = float3( 1.0f, uvc.y, -uvc.x);
    else if (face == 1u) d = float3(-1.0f, uvc.y,  uvc.x);
    else if (face == 2u) d = float3(uvc.x,  1.0f,  uvc.y);
    else if (face == 3u) d = float3(uvc.x, -1.0f, -uvc.y);
    else if (face == 4u) d = float3(uvc.x, uvc.y,  1.0f);
    else                 d = float3(-uvc.x, uvc.y, -1.0f);

    g_panTarget[tid.xy] = float4(sampleEquirect(g_panSource, g_panSampler, normalize(d)), 1.0f);
}

// ---- csCubeDownsample ----
// atlas mip l-1 → mip l，box 2×2（GL generateMipmap 等价）。SRV Load 带 mip 读
// （UAV load 16F 有 TypedUAVLoad feature 风险——SRV load 任意格式安全）。
// 256=2^8 块结构保证 2fx+1 不越 face 边界（无 clamp）。

cbuffer DsCB : register(b0)
{
    float2 g_dsSize;       // 目标 mip 尺寸（float 载体）
    float  g_dsSrcMip;     // 源 mip（l-1）
    float  g_dsSpare;
}

[numthreads(8, 8, 1)]
void csCubeDownsample(uint3 tid : SV_DispatchThreadID)
{
    const uint2 size = uint2(g_dsSize.xy);
    if (tid.x >= size.x || tid.y >= size.y) return;

    const uint fl = kCubeFace >> uint(g_dsSrcMip + 1.0f);   // 目标级 face 尺寸
    const uint face = tid.x / fl + 3u * (tid.y / fl);
    const uint fx = tid.x % fl, fy = tid.y % fl;
    const uint fls = fl * 2u;                               // 源 face 尺寸
    const uint sx = (face % 3u) * fls + 2u * fx;
    const uint sy = (face / 3u) * fls + 2u * fy;
    const uint mip = uint(g_dsSrcMip);

    float3 sum = float3(0.0f, 0.0f, 0.0f);
    sum += g_cubeSource.Load(uint3(sx,       sy,       mip)).rgb;
    sum += g_cubeSource.Load(uint3(sx + 1u,  sy,       mip)).rgb;
    sum += g_cubeSource.Load(uint3(sx,       sy + 1u,  mip)).rgb;
    sum += g_cubeSource.Load(uint3(sx + 1u,  sy + 1u,  mip)).rgb;
    g_dsTarget[tid.xy] = float4(sum * 0.25f, 1.0f);
}

// ---- csEnvMipCopy ----
// A22 诊断（2026-12-12）：copyTexture src mip>0 = DX12 device removed（1128 行
// 实锤），链 mip 回读改走 compute 直拷：SRV 绑源纹理 mip l 子资源（Texture2D
// 视图见子资源第 0 mip），UAV 绑同尺寸 mip0 临时纹，逐 texel 拷。只服务
// --dump-env + NL_DUMP_MIPS=1。
RWTexture2D<float4>   g_copyTarget : register(u0);
[numthreads(8, 8, 1)]
void csEnvMipCopy(uint3 tid : SV_DispatchThreadID)
{
    uint2 sz; g_copyTarget.GetDimensions(sz.x, sz.y);
    if (tid.x >= sz.x || tid.y >= sz.y) return;
    g_copyTarget[tid.xy] = g_cubeSource[tid.xy];
}

// ---- csIblPrefilterGgx ----
// 官方 filterColor GGX 分支逐行（ibl_filtering.frag L283-345）：
//   pdf = D_GGX(cosTheta, alpha)/4（alpha=roughness²，官方 Jacobian 约定）
//   lod = 0.5·log2(6·W²/(N·pdf))（computeLod，W=官方 textureSize=256）
//   roughness==0 → lod=u_lodBias（官方 L323-327 特判）
//   color += sample·NdotL；weight += NdotL；color/=weight（官方归一口径，
//   旧实现 Σ/N 是错的——weight 归一才是官方）

cbuffer PrefilterCB : register(b0)
{
    // volatile 16B：float2 尺寸 + roughness + samples（2026-11-27 口径：
    // CPU float 写入，uint2 声明位模式错位坑已勘误）
    float2 g_pfSize;       // 目标 mip 尺寸（float 载体）
    float  g_pfRoughness;  // 本 mip roughness（l/4，官方 cubeMapToGGX）
    float  g_pfSamples;    // N（官方 ggxSampleCount=1024）
}

// 官方 D_GGX（ibl_filtering.frag L124-128；第二参为 alpha）
float dGgxOfficial(float ndh, float alpha)
{
    const float a = ndh * alpha;
    const float k = alpha / (1.0f - ndh * ndh + a * a);
    return k * k * (1.0f / kPiEnv);
}

// 官方 computeLod（L277）
float computeLodOfficial(float pdf, float width, float sampleCount)
{
    return 0.5f * log2(6.0f * width * width / (sampleCount * pdf));
}

[numthreads(8, 8, 1)]
void csIblPrefilterGgx(uint3 tid : SV_DispatchThreadID)
{
    const uint2 size = uint2(g_pfSize.xy);
    if (tid.x >= size.x || tid.y >= size.y) return;

    // texel → face → 方向（写入映射与 dirToCubeAtlasUv 互逆）。
    // 2026-11-28 破案：mip l 的 face 尺寸 = 256>>l（atlas 768>>l×512>>l），
    // 固定 256 让 mip1..5 的 face/uv 全歪 → roughness>0 采样黑 → G 通道塌零
    //（球心 (255,0,0) vs 官方 (164,53,60) 实锤）。faceL 从 CB 尺寸推导。
    const uint faceL = uint(g_pfSize.x) / 3u;
    const uint face = tid.x / faceL + 3u * (tid.y / faceL);
    const float2 fc = (float2(tid.x % faceL, tid.y % faceL) + 0.5f) / float(faceL);
    const float2 uvc = fc * 2.0f - 1.0f;
    float3 n;
    if      (face == 0u) n = float3( 1.0f, uvc.y, -uvc.x);
    else if (face == 1u) n = float3(-1.0f, uvc.y,  uvc.x);
    else if (face == 2u) n = float3(uvc.x,  1.0f,  uvc.y);
    else if (face == 3u) n = float3(uvc.x, -1.0f, -uvc.y);
    else if (face == 4u) n = float3(uvc.x, uvc.y,  1.0f);
    else                 n = float3(-uvc.x, uvc.y, -1.0f);
    n = normalize(n);

    const float roughness = g_pfRoughness;
    const float alpha = roughness * roughness;
    const uint nSamples = uint(g_pfSamples);

    float3 tangent, bitangent;
    generateTBN(n, tangent, bitangent);

    float3 color = float3(0.0f, 0.0f, 0.0f);
    float weight = 0.0f;

    for (uint i = 0; i < nSamples; ++i) {
        const float2 xi = hammersley2d(i, nSamples);

        // 官方 GGX(xi, roughness)（L135-156）
        const float cosTheta = saturate(sqrt((1.0f - xi.y) / (1.0f + (alpha * alpha - 1.0f) * xi.y)));
        const float sinTheta = sqrt(1.0f - cosTheta * cosTheta);
        const float phi = 2.0f * kPiEnv * xi.x;
        const float pdf = dGgxOfficial(cosTheta, alpha) / 4.0f;

        // 官方 getImportanceSample 局部→世界（L242-249；slang 行主序陷阱——
        // GLSL TBN*local 逐基展开，不用矩阵乘）
        const float3 h = normalize(
            tangent * (sinTheta * cos(phi)) +
            bitangent * (sinTheta * sin(phi)) +
            n * cosTheta);

        // 官方 filterColor GGX 分支（L314-332）
        float lod = computeLodOfficial(pdf, kCubeFaceF, float(nSamples));
        const float3 v = n;
        const float3 l = normalize(reflect(-v, h));
        const float ndl = dot(n, l);
        if (ndl > 0.0f) {
            if (roughness == 0.0f)
                lod = 0.0f;   // 官方 u_lodBias=0（防 roughness=0 lod 过高）
            color += sampleCubeAtlas(g_cubeSource, l, lod) * ndl;
            weight += ndl;
        }
    }

    if (weight != 0.0f)
        color /= weight;
    else
        color /= float(nSamples);
    g_ggxTarget[tid.xy] = float4(color, 1.0f);
}

// ---- csIblLambertian ----
// 官方 filterColor Lambertian 分支（L301-313）：cosine 采样 N=2048；
// 样本 lod = computeLod(pdf)（防火萤官方注释）；Σcolor/N（cosine 加权与
// pdf=cosθ/π 约分抵消，官方注释明示）。

cbuffer LambertCB : register(b0)
{
    float2 g_lamSize;
    float  g_lamSpare1;
    float  g_lamSamples;   // N（官方 lambertianSampleCount=2048）
}

[numthreads(8, 8, 1)]
void csIblLambertian(uint3 tid : SV_DispatchThreadID)
{
    const uint2 size = uint2(g_lamSize.xy);
    if (tid.x >= size.x || tid.y >= size.y) return;

    const uint face = tid.x / kCubeFace + 3u * (tid.y / kCubeFace);
    const float2 fc = (float2(tid.x % kCubeFace, tid.y % kCubeFace) + 0.5f) / kCubeFaceF;
    const float2 uvc = fc * 2.0f - 1.0f;
    float3 n;
    if      (face == 0u) n = float3( 1.0f, uvc.y, -uvc.x);
    else if (face == 1u) n = float3(-1.0f, uvc.y,  uvc.x);
    else if (face == 2u) n = float3(uvc.x,  1.0f,  uvc.y);
    else if (face == 3u) n = float3(uvc.x, -1.0f, -uvc.y);
    else if (face == 4u) n = float3(uvc.x, uvc.y,  1.0f);
    else                 n = float3(-uvc.x, uvc.y, -1.0f);
    n = normalize(n);

    float3 tangent, bitangent;
    generateTBN(n, tangent, bitangent);

    float3 color = float3(0.0f, 0.0f, 0.0f);
    const uint nSamples = uint(g_lamSamples);
    for (uint i = 0; i < nSamples; ++i) {
        const float2 xi = hammersley2d(i, nSamples);
        // 官方 Lambertian(xi)（L200-213）：cosTheta=sqrt(1-xi.y)
        const float cosTheta = sqrt(1.0f - xi.y);
        const float sinTheta = sqrt(xi.y);
        const float phi = 2.0f * kPiEnv * xi.x;
        const float pdf = cosTheta / kPiEnv;
        const float lod = computeLodOfficial(pdf, kCubeFaceF, float(nSamples));

        const float3 h = normalize(
            tangent * (sinTheta * cos(phi)) +
            bitangent * (sinTheta * sin(phi)) +
            n * cosTheta);
        color += sampleCubeAtlas(g_cubeSource, h, lod);
    }
    g_lamTarget[tid.xy] = float4(color / float(nSamples), 1.0f);
}

// ---- csIblBrdfLut ----
// 公式已抄官方（vSmithGGXCorrelated a2=rough⁴ + V_pdf + ×4/N）；采样序列换
// Hammersley 对齐官方 getImportanceSample；N=512（官方 JS）。

cbuffer LutCB : register(b0)
{
    float2 g_lutSize;      // 1024²（官方 lutResolution）
    float  g_lutSamples;   // N=512
    float  g_lutSpare;
}

// 官方 V_SmithGGXCorrelated（ibl_filtering.frag L349-354）
float vSmithGGXCorrelated(float nov, float nol, float roughness)
{
    const float a2 = roughness * roughness * roughness * roughness;
    const float ggxv = nol * sqrt(nov * nov * (1.0f - a2) + a2);
    const float ggxl = nov * sqrt(nol * nol * (1.0f - a2) + a2);
    return 0.5f / (ggxv + ggxl);
}

// 官方 LUT GGX 分支逐行（L364-425）：V_pdf = V·VdotH·NdotL/NdotH；
// 输出 (4A,4B)/N（Jacobian 4 抽出）。
float2 integrateBrdf(float ndv, float roughness, uint sampleIdx, uint nSamples)
{
    const float alpha = roughness * roughness;
    const float3 v = float3(sqrt(1.0f - ndv * ndv), 0.0f, ndv);
    const float3 n = float3(0.0f, 0.0f, 1.0f);

    const float2 xi = hammersley2d(sampleIdx, nSamples);
    const float cosTheta = saturate(sqrt((1.0f - xi.y) / (1.0f + (alpha * alpha - 1.0f) * xi.y)));
    const float sinTheta = sqrt(1.0f - cosTheta * cosTheta);
    const float phi = 2.0f * kPiEnv * xi.x;
    const float3 h = float3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
    const float3 l = normalize(2.0f * dot(v, h) * h - v);

    const float ndl = saturate(l.z);
    const float ndh = saturate(h.z);
    const float vdh = saturate(dot(v, h));
    if (ndl <= 0.0f || ndh <= 0.0f) return float2(0.0f, 0.0f);
    // ndh→0 时 vPdf→inf 防御（16F canonical 掩盖 / 32F 显式剪枝，官方
    // HALF_FLOAT 写入自动 canonical 同效果；正常样本值域远小于 8）
    const float vPdf = vSmithGGXCorrelated(ndv, ndl, roughness) * vdh * ndl / max(ndh, 1e-4f);
    if (!(vPdf < 8.0f)) return float2(0.0f, 0.0f);
    const float fc = (1.0f - vdh);
    const float f5 = fc * fc * fc * fc * fc;
    return float2((1.0f - f5) * vPdf, f5 * vPdf);
}

[numthreads(8, 8, 1)]
void csIblBrdfLut(uint3 tid : SV_DispatchThreadID)
{
    const uint2 size = uint2(g_lutSize);
    if (tid.x >= size.x || tid.y >= size.y) return;

    const float2 uv = (float2(tid.xy) + 0.5f) / float2(size);
    const float ndv = uv.x;
    const float roughness = uv.y;
    float2 sum = float2(0.0f, 0.0f);
    const uint nSamples = uint(g_lutSamples);
    for (uint i = 0; i < nSamples; ++i)
        sum += integrateBrdf(ndv, roughness, i, nSamples);
    // 官方：Jacobian 4 抽出循环外 → (4A, 4B)/N
    float4 prev = g_lutTarget[tid.xy];
    // sheen E LUT（官方 lut_sheen_E，VENDOR.md）占位上传灌在 .a——两条写出
    // 都保留 prev.a，bake 链只覆盖 .rgb。
    g_lutTarget[tid.xy] = float4(sum * 4.0f / float(nSamples), prev.b, prev.a);
}

// ---- vsEnvBg / psEnvBg（背景通道；骨架 = sky_bg.slang 全文复刻；不变）----

cbuffer EnvBgCB : register(b2)
{
    float4x4 g_invVP;      // CPU invViewProj（Mesa 口径，skyBgCB 同源）
    float4   g_eye;        // xyz
    float4   g_sizeIntensity; // xy = viewport，z = 背景强度，w = 曝光（--exposure 对齐官方全帧作用）
    // A1（官方 environment_renderer.js:69-90）：x/y = cos/sin(环境旋转)，
    // z = 背景 lod（blurEnv 开 = 0.6·(u_MipCount−1) = 2.4；<0 = 旧 equirect 路径）
    float4   g_envRot;
};

struct EnvBgOut
{
    float4 position : SV_Position;
};

EnvBgOut vsEnvBg(uint vid : SV_VertexID)
{
    EnvBgOut o;
    const float2 p = float2(float((vid << 1u) & 2u), float(vid & 2u));
    o.position = float4(p * 2.0f - 1.0f, 0.0f, 1.0f);   // z=0.0：sky_bg 文件头同款勘误
    return o;
}

float4 psEnvBg(EnvBgOut input) : SV_Target
{
    const float2 size = g_sizeIntensity.xy;
    const uint2 pixel = uint2(input.position.xy);
    const float3 wpFar = gbReconstructWorldPos(pixel, 1.0f, size, g_invVP);
    const float3 vd = normalize(wpFar - g_eye.xyz);
    // A1（官方 cubemap.vert:11-15 + cubemap.frag:19 + environment_renderer.js:69-73）：
    // 背景取 GGX 预滤波链，采样方向先过 u_EnvRotation（rotateEnvDir 同式），
    // blurEnv 缺省开 → lod = 0.6·(u_MipCount−1) = 2.4。g_envRot.z < 0 = 旧口径。
    const float3 vdr = float3(g_envRot.x * vd.x + g_envRot.y * vd.z, vd.y,
                              -g_envRot.y * vd.x + g_envRot.x * vd.z);
    // M-TM0：只乘背景强度（g_sizeIntensity.z）。曝光 g_sizeIntensity.w 不再在
    // 这里乘——已移到 psTonemap 对整帧乘一次，否则背景会被连乘两次。
    const float3 env = (g_envRot.z >= 0.0f)
        ? sampleCubeAtlas(g_bgPrefilter, vdr, g_envRot.z) * g_sizeIntensity.z
        : sampleEquirect(g_bgEquirect, g_bgSampler, vd) * g_sizeIntensity.z;
    // M-TM0（2026-12-11）：背景只写线性色（强度已乘）。曝光 / 色调映射 / gamma
    // 统一由 psTonemap 对整帧做一次——旧口径在背景 shader 内跑 ACES，使透射
    // 采样缓冲存到已映射值（玻璃双重 tonemap 根因）。官方 cubemap.frag:17-25
    // 同样只写线性 + toneMapFlag=2。
    return float4(env, 1.0f);
}

// ============================================================================
// 效果对齐 P0-3：Charlie sheen PMREM + Charlie LUT（官方 _ref_ibl_filtering.frag）
// 官方 sheen IBL 用专门 Charlie 分布卷积（N=64），引擎此前用 GGX 低 lod 近似
// → 布料绒面高光形状/能量都不对。Charlie NDF / 重要性采样 / LUT C 通道逐行抄
// E:/UE_STUDY_2026/_ref_ibl_filtering.frag（D_Charlie L172 / Charlie L182 /
// LUT cCharlie L408）。
// ============================================================================

float dCharlieEnv(float sheenRoughness, float ndh) {
    const float r = max(sheenRoughness, 1e-6f);
    const float invR = 1.0f / r;
    const float sin2h = 1.0f - ndh * ndh;
    return (2.0f + invR) * pow(sin2h, invR * 0.5f) / (2.0f * kPiEnv);
}

// Charlie 重要性采样（官方 L182-197）：alpha = roughness²，sinTheta =
// pow(xi.y, alpha/(2alpha+1))，pdf = D_Charlie(alpha, cosTheta)/4。
void importanceSampleCharlie(float2 xi, float roughness,
                             out float3 hLocal, out float pdf) {
    const float alpha = roughness * roughness;
    const float sinTheta = pow(xi.y, alpha / (2.0f * alpha + 1.0f));
    const float cosTheta = sqrt(max(0.0f, 1.0f - sinTheta * sinTheta));
    const float phi = 2.0f * kPiEnv * xi.x;
    hLocal = float3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
    pdf = dCharlieEnv(alpha, cosTheta) / 4.0f;
}

// Charlie PMREM：与 csIblPrefilterGgx 同结构，只换采样分布。N=64（官方
// sheenSampleCount=64，Charlie 方差低无需 1024）。
[numthreads(8, 8, 1)]
void csIblPrefilterCharlie(uint3 tid : SV_DispatchThreadID)
{
    const uint2 size = uint2(g_pfSize.xy);
    if (tid.x >= size.x || tid.y >= size.y) return;

    const uint faceL = uint(g_pfSize.x) / 3u;
    const uint face = tid.x / faceL + 3u * (tid.y / faceL);
    const float2 fc = (float2(tid.x % faceL, tid.y % faceL) + 0.5f) / float(faceL);
    const float2 uvc = fc * 2.0f - 1.0f;
    float3 n;
    if      (face == 0u) n = float3( 1.0f, uvc.y, -uvc.x);
    else if (face == 1u) n = float3(-1.0f, uvc.y,  uvc.x);
    else if (face == 2u) n = float3(uvc.x,  1.0f,  uvc.y);
    else if (face == 3u) n = float3(uvc.x, -1.0f, -uvc.y);
    else if (face == 4u) n = float3(uvc.x, uvc.y,  1.0f);
    else                 n = float3(-uvc.x, uvc.y, -1.0f);
    n = normalize(n);

    const float roughness = g_pfRoughness;
    const uint nSamples = uint(g_pfSamples);
    float3 tangent, bitangent;
    generateTBN(n, tangent, bitangent);

    float3 color = float3(0.0f, 0.0f, 0.0f);
    float weight = 0.0f;
    for (uint i = 0; i < nSamples; ++i) {
        const float2 xi = hammersley2d(i, nSamples);
        float3 hLocal; float pdf;
        importanceSampleCharlie(xi, roughness, hLocal, pdf);
        const float3 h = normalize(
            tangent * hLocal.x + bitangent * hLocal.y + n * hLocal.z);
        float lod = computeLodOfficial(pdf, kCubeFaceF, float(nSamples));
        const float3 l = normalize(reflect(-n, h));
        const float ndl = dot(n, l);
        if (ndl > 0.0f) {
            if (roughness == 0.0f) lod = 0.0f;
            color += sampleCubeAtlas(g_cubeSource, l, lod) * ndl;
            weight += ndl;
        }
    }
    if (weight != 0.0f) color /= weight;
    else color /= float(nSamples);
    g_ggxTarget[tid.xy] = float4(color, 1.0f);
}

// Charlie LUT：写入 g_lutTarget 的 B 通道（官方 LUT cCharlie：C +=
// V_Ashikhmin·D_Charlie·NdotL·VdotH，返回 4·2π·C/N；A/B=0）。LUT 纹理从
// RG32F 扩到 RGBA32F 后本 compute 与 GGX LUT 共用同一张（GGX 写 RG，Charlie
// 写 B，互不覆盖——dispatch 顺序 GGX 先、Charlie 后，Charlie 只写 .b）。
float vAshikhmin(float ndl, float ndv) {
    return clamp(1.0f / (4.0f * (ndl + ndv - ndl * ndv)), 0.0f, 1.0f);
}

[numthreads(8, 8, 1)]
void csIblCharlieLut(uint3 tid : SV_DispatchThreadID)
{
    const uint2 size = uint2(g_lutSize);
    if (tid.x >= size.x || tid.y >= size.y) return;
    const float2 uv = (float2(tid.xy) + 0.5f) / float2(size);
    const float ndv = uv.x;
    const float roughness = uv.y;
    const uint nSamples = uint(g_lutSamples);
    const float3 v = float3(sqrt(1.0f - ndv * ndv), 0.0f, ndv);
    float c = 0.0f;
    for (uint i = 0; i < nSamples; ++i) {
        const float2 xi = hammersley2d(i, nSamples);
        float3 hLocal; float pdf;
        importanceSampleCharlie(xi, roughness, hLocal, pdf);
        const float3 h = hLocal;
        const float3 l = normalize(2.0f * dot(v, h) * h - v);
        const float ndl = saturate(l.z);
        const float ndh = saturate(h.z);
        const float vdh = saturate(dot(v, h));
        if (ndl > 0.0f)
            c += vAshikhmin(ndl, ndv) * dCharlieEnv(roughness, ndh) * ndl * vdh;
    }
    // 官方：4·2π·C/N。PG 侧 g_lutTarget 是 RWTexture2D<float4>（扩槽后），
    // 只写 .b 保留 GGX 已写的 .rg。
    const float brdf = 4.0f * 2.0f * kPiEnv * c / float(nSamples);
    float4 prev = g_lutTarget[tid.xy];
    g_lutTarget[tid.xy] = float4(prev.rg, brdf, prev.a);
}

// ============================================================================
// M-TM1: csTxMip — 透射 resolve 目标的 box 2×2 降采样（官方 generateMipmap 等价）。
// 与 csSSRMip 同形制：均值 2×2、边界 clamp；src/dst 用各自 mip 子资源 SRV/UAV
// 逐 dispatch 传入（g_txMipRect = 源尺寸.xy / 目标尺寸.zw）。线性 RGBA8 链。
// ============================================================================
[shader("compute")]
[numthreads(8, 8, 1)]
void csTxMip(uint3 tid : SV_DispatchThreadID)
{
    const uint2 tgt = uint2(g_txMipRect.zw);
    if (tid.x >= tgt.x || tid.y >= tgt.y) return;
    const int srcW = int(g_txMipRect.x), srcH = int(g_txMipRect.y);
    const int2 base = int2(2u * tid.x, 2u * tid.y);
    const int2 lo   = int2(min(base.x,     srcW - 1), min(base.y,     srcH - 1));
    const int2 hi   = int2(min(base.x + 1, srcW - 1), min(base.y + 1, srcH - 1));
    float4 v = g_txMipSrc.Load(int3(lo.x, lo.y, 0));
    v += g_txMipSrc.Load(int3(hi.x, lo.y, 0));
    v += g_txMipSrc.Load(int3(lo.x, hi.y, 0));
    v += g_txMipSrc.Load(int3(hi.x, hi.y, 0));
    g_txMipDst[tid.xy] = v * 0.25f;
}

// ============================================================================
// M-AA0: csTaa — 主画面 TAA resolve（tonemap 前，HDR 域 + bevy 可逆 tonemap）。
// M-AA1 增量：①disocclusion 深度拒绝（taaPrevUvZ 返回期望 deviceZ，与 t3=上帧
// 场景深度比对，命中当帧 current-only）；②jitter 序列升级 R2（CPU 侧 viewer 注入，
// Carrot CameraBufferObject.cpp r2Sequence 塑料数口径）。
// 参考实读（2026-12-12，docs/M-AA0-PLAN.md §1）：bevy taa.wesl（构件主参照：
// closest-depth 5-tap 十字、5-tap Catmull-Rom 忽略角点、3x3 YCoCg 方差
// clip-towards-AABB-center、confidence 存 alpha、off-screen 拒绝、RESET 路径、
// 可逆 tonemap 进出）；Carrot taa.slang（3x3 min/max 反例不取；velocity 由
// gbuffer 顶点阶段写——我方 vis-buffer 无顶点输出，改深度反投影 inline 算，
// gbReconstructWorldPos 同款口径）；UE 5.5（Halton 口径列升级路径，只读）。
// jitter 在 CPU 侧注入渲染 mvp（bevy 8 点 Halton(2,3)-0.5 表 + Carrot 左乘
// 平移矩阵）；velocity 用 unjittered 双帧矩阵，天然不含 jitter（bevy 口径）。
// 我方 D32 deviceZ 语义 0=near 1=far（与 bevy depth 1.0=nearest 相反）：
// closest-depth 取 **最小** deviceZ（Carrot view-z 同向）。
// ============================================================================
Texture2D<float4>     g_taaCur     : register(t0);  // hdrSceneColor_（线性 HDR）
Texture2D<float>      g_taaDepth   : register(t1);  // taaDepth_[phase]（D32，deviceZ，本帧）
Texture2D<float4>     g_taaHistory : register(t2);  // 上一帧 history（tonemap 域，a=confidence）
Texture2D<float>      g_taaPrevDepth : register(t3);  // taaDepth_[1-phase]（上帧场景深度，M-AA1 disocclusion 拒绝）
Texture2D<float2>     g_taaVel     : register(t4);  // velocity_（RG16F；非零=逐物体速度 M-AA1，零=相机路径）
RWTexture2D<float4>   g_taaOut     : register(u0);  // resolve 输出（copy 回 hdrSceneColor_）
RWTexture2D<float4>   g_taaHistWr  : register(u1);  // history write（ping-pong 另一张）
SamplerState          g_taaSampler : register(s0);
cbuffer TaaCB : register(b0)
{
    float4x4 g_taaCurVP;      // 本帧 unjittered viewProj（列主序，mul(M,v)=M*v）
    float4x4 g_taaPrevVP;     // 上一帧 unjittered viewProj
    float4x4 g_taaInvCurVP;   // inverseMat4(curVP)（CPU 求逆，M8.2/probe/ssr 同款）
    float4   g_taaParams;     // x = width, y = height, z = reset(0/1), w = disocclusion 相对容差（M-AA1，CPU 下发 0.01）
};

// bevy taa.wesl 同款常量（经验值）：history 混合率上下限
static const float kTaaHistoryBlend      = 0.1f;
static const float kTaaMinHistoryBlend   = 0.015f;

// 可逆 tonemap（bevy taa.wesl / GPUOpen reversible tonemapper）：HDR 域进出、
// clip/混合在 tonemap 域做 —— TAA 质量口径（bevy 注释：tonemap 域 clip 更稳）。
float taaMax3(float3 c) { return max(c.r, max(c.g, c.b)); }
float3 taaTonemap(float3 c)       { return c * rcp(taaMax3(c) + 1.0f); }
float3 taaReverseTonemap(float3 c){ return c * rcp(1.0f - taaMax3(c)); }

// Playdead（MIT）：YCoCg 与 clip-towards-AABB-center（bevy taa.wesl 逐字口径）
float3 taaRgbToYCoCg(float3 rgb)
{
    return float3(rgb.r / 4.0f + rgb.g / 2.0f + rgb.b / 4.0f,
                  rgb.r / 2.0f - rgb.b / 2.0f,
                  -rgb.r / 4.0f + rgb.g / 2.0f - rgb.b / 4.0f);
}
float3 taaYCoCgToRgb(float3 ycocg)
{
    return saturate(float3(ycocg.x + ycocg.y - ycocg.z,
                           ycocg.x + ycocg.z,
                           ycocg.x - ycocg.y - ycocg.z));
}
float3 taaClipTowardsAabbCenter(float3 historyColor, float3 aabbMin, float3 aabbMax)
{
    const float3 pClip  = 0.5f * (aabbMax + aabbMin);
    const float3 eClip  = 0.5f * (aabbMax - aabbMin) + 0.00000001f;
    const float3 vClip  = historyColor - pClip;
    const float3 vUnit  = vClip / eClip;
    const float  maUnit = taaMax3(abs(vUnit));
    return (maUnit > 1.0f) ? (pClip + vClip / maUnit) : historyColor;
}

// 深度 → 上一帧 uv + 期望 deviceZ（deviceZ 反投影 → unjittered prevVP 投影；
// gbuffer_common gbReconstructWorldPos 的 uv↔ndc 口径：ndc = (uv*2-1, 1-uv*2)）。
// 返回 z = prevClip.z/w —— M-AA1 disocclusion 拒绝与上帧实测深度比对用。
float3 taaPrevUvZ(float2 uv, float deviceZ)
{
    const float2 ndc  = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    const float4 h    = mul(g_taaInvCurVP, float4(ndc, deviceZ, 1.0f));
    const float3 wpos = h.xyz / h.w;
    const float4 hp   = mul(g_taaPrevVP, float4(wpos, 1.0f));
    const float2 ndcP = hp.xy / hp.w;
    return float3((ndcP.x + 1.0f) * 0.5f, (1.0f - ndcP.y) * 0.5f, hp.z / hp.w);
}

float3 taaSampleHistory(float2 uv) { return g_taaHistory.SampleLevel(g_taaSampler, uv, 0.0f).rgb; }

// bevy 5-tap Catmull-Rom（忽略角点，CoD DTLAA slide 68）—— history 卷积采样。
float3 taaCatmullRomHistory(float2 historyUv, float2 texelSize)
{
    const float2 samplePos   = historyUv / texelSize;
    const float2 texelCenter = floor(samplePos - 0.5f) + 0.5f;
    const float2 f  = samplePos - texelCenter;
    const float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
    const float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
    const float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    const float2 w3 = f * f * (-0.5f + 0.5f * f);
    const float2 w12 = w1 + w2;
    const float2 p0  = (texelCenter - 1.0f) * texelSize;
    const float2 p3  = (texelCenter + 2.0f) * texelSize;
    const float2 p12 = (texelCenter + w2 / w12) * texelSize;
    float3 c = taaSampleHistory(float2(p12.x, p0.y))  * (w12.x * w0.y);
    c += taaSampleHistory(float2(p0.x,  p12.y)) * (w0.x * w12.y);
    c += taaSampleHistory(float2(p12.x, p12.y)) * (w12.x * w12.y);
    c += taaSampleHistory(float2(p3.x,  p12.y)) * (w3.x * w12.y);
    c += taaSampleHistory(float2(p12.x, p3.y))  * (w12.x * w3.y);
    return c;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void csTaa(uint3 tid : SV_DispatchThreadID)
{
    const float2 size = g_taaParams.xy;
    const uint2 dim = uint2(size);
    if (tid.x >= dim.x || tid.y >= dim.y) return;
    const float2 texelSize = 1.0f / size;
    const float2 uv = (float2(tid.xy) + 0.5f) * texelSize;

    const float4 originalColor = g_taaCur.Load(int3(int(tid.x), int(tid.y), 0));
    float3 currentColor = taaTonemap(originalColor.rgb);

    float historyConfidence;
    if (g_taaParams.z > 0.0f) {
        // RESET（bevy 口径）：current-only，history 预热为「下帧全信」。
        historyConfidence = 1.0f / kTaaMinHistoryBlend;
        g_taaOut[tid.xy]    = float4(taaReverseTonemap(currentColor), originalColor.a);
        g_taaHistWr[tid.xy] = float4(currentColor, historyConfidence);
        return;
    }

    // closest-depth 5-tap 十字（中心+4角）：我方 deviceZ 最小 = 最近。
    const float2 dOff = texelSize * 2.0f;
    const float2 dUvTl = uv + float2(-dOff.x,  dOff.y);
    const float2 dUvTr = uv + float2( dOff.x,  dOff.y);
    const float2 dUvBl = uv + float2(-dOff.x, -dOff.y);
    const float2 dUvBr = uv + float2( dOff.x, -dOff.y);
    float2 closestUv = uv;
    float closestDepth = g_taaDepth.Load(int3(int(tid.x), int(tid.y), 0));
    float dTl = g_taaDepth.SampleLevel(g_taaSampler, dUvTl, 0.0f);
    float dTr = g_taaDepth.SampleLevel(g_taaSampler, dUvTr, 0.0f);
    float dBl = g_taaDepth.SampleLevel(g_taaSampler, dUvBl, 0.0f);
    float dBr = g_taaDepth.SampleLevel(g_taaSampler, dUvBr, 0.0f);
    if (dTl < closestDepth) { closestUv = dUvTl; closestDepth = dTl; }
    if (dTr < closestDepth) { closestUv = dUvTr; closestDepth = dTr; }
    if (dBl < closestDepth) { closestUv = dUvBl; closestDepth = dBl; }
    if (dBr < closestDepth) { closestUv = dUvBr; }

    // 重投影：逐物体 velocity 优先（M-AA1），非零 → 直接用（深度反投影对
    // 物体运动不成立，disocclusion 拒绝一并跳过——prevReproj.z 置 -1 关闸）；
    // 零（静态/天空/首帧）→ inline 相机版 velocity（unjittered 双帧矩阵）。
    const float2 objVel = g_taaVel.Load(int3(int(tid.x), int(tid.y), 0)).xy;
    float3 prevReproj;
    float2 motion;
    float2 historyUvClean;
    if (dot(objVel, objVel) > 1.0e-12f) {
        motion = objVel;
        historyUvClean = uv - objVel;
        prevReproj = float3(0.0f, 0.0f, -1.0f);
    } else {
        prevReproj = taaPrevUvZ(closestUv, closestDepth);
        motion = closestUv - prevReproj.xy;
        historyUvClean = uv - motion;
    }

    float3 historyColor = taaCatmullRomHistory(historyUvClean, texelSize);

    // 3x3 YCoCg 方差 clip（tonemap 域；bevy 同款 9-tap）。
    // ⚠️ 矩（moment1/2 → AABB）必须与被 clip 的 history 同在 YCoCg 域：bevy
    // taa.wesl 逐字口径。首版实锤（AA0 证据板）：AABB 算在 RGB 域、clip 在
    // YCoCg 域 → RGB 均值被当 YCoCg 反变换，铜色 (0.44,0.33,0.23) →
    // (0.54,0.67,0) 整幅偏绿。
    const float2 ts = texelSize;
    float3 sTl = taaTonemap(g_taaCur.SampleLevel(g_taaSampler, uv + float2(-ts.x,  ts.y), 0.0f).rgb);
    float3 sTm = taaTonemap(g_taaCur.SampleLevel(g_taaSampler, uv + float2( 0.0f,   ts.y), 0.0f).rgb);
    float3 sTr = taaTonemap(g_taaCur.SampleLevel(g_taaSampler, uv + float2( ts.x,   ts.y), 0.0f).rgb);
    float3 sMl = taaTonemap(g_taaCur.SampleLevel(g_taaSampler, uv + float2(-ts.x,   0.0f), 0.0f).rgb);
    float3 sMm = currentColor;
    float3 sMr = taaTonemap(g_taaCur.SampleLevel(g_taaSampler, uv + float2( ts.x,   0.0f), 0.0f).rgb);
    float3 sBl = taaTonemap(g_taaCur.SampleLevel(g_taaSampler, uv + float2(-ts.x,  -ts.y), 0.0f).rgb);
    float3 sBm = taaTonemap(g_taaCur.SampleLevel(g_taaSampler, uv + float2( 0.0f,  -ts.y), 0.0f).rgb);
    float3 sBr = taaTonemap(g_taaCur.SampleLevel(g_taaSampler, uv + float2( ts.x,  -ts.y), 0.0f).rgb);
    const float3 yTl = taaRgbToYCoCg(sTl);
    const float3 yTm = taaRgbToYCoCg(sTm);
    const float3 yTr = taaRgbToYCoCg(sTr);
    const float3 yMl = taaRgbToYCoCg(sMl);
    const float3 yMm = taaRgbToYCoCg(sMm);
    const float3 yMr = taaRgbToYCoCg(sMr);
    const float3 yBl = taaRgbToYCoCg(sBl);
    const float3 yBm = taaRgbToYCoCg(sBm);
    const float3 yBr = taaRgbToYCoCg(sBr);
    const float3 moment1 = yTl + yTm + yTr + yMl + yMm + yMr + yBl + yBm + yBr;
    const float3 moment2 = yTl*yTl + yTm*yTm + yTr*yTr + yMl*yMl + yMm*yMm + yMr*yMr + yBl*yBl + yBm*yBm + yBr*yBr;
    const float3 mean = moment1 / 9.0f;
    const float3 variance = moment2 / 9.0f - mean * mean;
    const float3 stdDev = sqrt(max(variance, float3(0.0f, 0.0f, 0.0f)));
    historyColor = taaClipTowardsAabbCenter(taaRgbToYCoCg(historyColor),
                                            mean - stdDev, mean + stdDev);
    historyColor = taaYCoCgToRgb(historyColor);

    // confidence（bevy 口径）：静止累积、运动重置；混合率 = clamp(1/conf, min, default)
    historyConfidence = g_taaHistory.Load(int3(int(tid.x), int(tid.y), 0)).a;
    const float2 pixelMotion = abs(motion) * size;
    if (pixelMotion.x < 0.01f && pixelMotion.y < 0.01f) historyConfidence += 10.0f;
    else                                                historyConfidence = 1.0f;
    float currentColorFactor = clamp(1.0f / historyConfidence, kTaaMinHistoryBlend, kTaaHistoryBlend);

    // off-screen 拒绝（bevy）
    if (any(saturate(historyUvClean) != historyUvClean)) {
        currentColorFactor = 1.0f;
        historyConfidence = 1.0f;
    }

    // disocclusion 深度拒绝（M-AA1；bevy/Carrot taa 均无此构件——UE parallax
    // reprojection field 同症状，标准做法：重投影期望 deviceZ vs 上帧实测比对）。
    // 我方 deviceZ 0=near 1=far，远处非线性压缩 → 相对容差 g_taaParams.w
    // （CPU 下发 0.01）。命中 = 上帧该像素是别的表面 → 当帧 current-only
    // （off-screen 同款），防 ghost 拖尾。
    if (closestDepth < 1.0f && prevReproj.z > 0.0f && prevReproj.z < 1.0f) {
        const float prevZMeas = g_taaPrevDepth.SampleLevel(g_taaSampler, historyUvClean, 0.0f);
        if (abs(prevZMeas - prevReproj.z) > g_taaParams.w * prevReproj.z) {
            currentColorFactor = 1.0f;
            historyConfidence = 1.0f;
        }
    }

    currentColor = lerp(historyColor, currentColor, currentColorFactor);
    g_taaOut[tid.xy]    = float4(taaReverseTonemap(currentColor), originalColor.a);
    g_taaHistWr[tid.xy] = float4(currentColor, historyConfidence);
}
