// Shadow of War Temporal Super Resolution (self-contained)
//
// A winhttp.dll proxy that hooks Shadow of War's D3D11 renderer and runs its own
// temporal super-resolution compute shader at the final swapchain composite.
//
// Why winhttp.dll? Shadow of War imports WinHttpAddRequestHeaders, so replacing
// winhttp.dll gets this DLL loaded at process start on both Windows and Proton
// without touching DXGI (DXVK's DXGI layer stays intact). The few WinHTTP entry
// points used by the game are forwarded to the real system winhttp.dll.
//
// Pipeline integration (Shadow of War 1.21 Steam):
//   depth/MV CS 0x0E095BB1 : CS SRV1 = main depth buffer
//   TAA PS      0x8D06D556 : PS SRV0 = UV motion, SRV1 = scene, SRV4.a = render ID, RTV = TAA out
//   TAA PS      0x75F11673 : PS SRV0 = scene color, no motion vectors
//   Tonemap     0xA4592384 / 0xFD32C367
//   Swapchain   0x09C22C0E (SDR) / 0x68EABB8D (HDR) : SRV0 = tonemapped scene, SRV1 = UI
//
// Per frame:
//   1. Capture the depth SRV from the depth/MV compute pass.
//   2. Capture the motion-vector SRV (and raw scene color for the optional TAA
//      bypass) from the TAA pass.
//   3. Decode the current jitter phase from the TAA delta at cb0[31].xy.
//   4. Optionally bypass the game's TAA resolve with a CopyResource of the raw
//      jittered scene so this mod does the temporal accumulation.
//   5. At the swapchain pass, dispatch a compute shader that:
//        - Catmull-Rom upscales the low-resolution scene to output resolution,
//        - reprojects last frame's output-resolution history with depth + UV
//          motion vectors,
//        - does neighborhood-clamped temporal accumulation (TSR),
//      then substitutes the full-resolution result for SRV0 in the game's own
//      swapchain shader. That shader still composites the UI (SRV1) at native
//      output resolution.

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <winhttp.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cmath>
#include <array>
#include <string>
#include <unordered_map>

#include "jitter.h"
#include "toggle_gesture.h"

// ---------------------------------------------------------------------------
// Known shader hashes (CRC32 of DXBC, Shadow of War 1.21 Steam)
// ---------------------------------------------------------------------------
static constexpr uint32_t kHashDepthMvCS  = 0x0E095BB1;
static constexpr uint32_t kHashTaa        = 0x8D06D556;
static constexpr uint32_t kHashTaaNoVel   = 0x75F11673;
static constexpr uint32_t kHashTonemapA   = 0xA4592384;
static constexpr uint32_t kHashTonemapB   = 0xFD32C367;
static constexpr uint32_t kHashSwapchainA = 0x68EABB8D; // HDR
static constexpr uint32_t kHashSwapchainB = 0x09C22C0E; // SDR

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static FILE* g_log = nullptr;
static SRWLOCK g_logLock = SRWLOCK_INIT;

static void Log(const char* fmt, ...)
{
    if (!g_log) return;
    AcquireSRWLockExclusive(&g_logLock);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    ReleaseSRWLockExclusive(&g_logLock);
}

static void LogOnce(bool& flag, const char* fmt, ...)
{
    if (flag) return;
    flag = true;
    if (!g_log) return;
    AcquireSRWLockExclusive(&g_logLock);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    ReleaseSRWLockExclusive(&g_logLock);
}

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------
struct Config
{
    bool enable = true;
    bool bypassGameTaa = true;
    float blendBase = 0.12f;      // current-frame weight in static areas
    float depthThreshold = 0.01f; // reversed-Z depth rejection threshold
    float clampExpand = 0.02f;    // neighborhood clamp expansion in gamma space
    float mvSign = 1.0f;          // set to -1 if reprojection moves the wrong way
    float jitterSign = 1.0f;      // set to -1 if TAA jitter correction is inverted
    int logLevel = 1;             // 0 = off, 1 = normal, 2 = verbose
};

static Config g_cfg;
static char g_exeDir[MAX_PATH] = {};
static char g_pluginDir[MAX_PATH] = {};
static HMODULE g_selfModule = nullptr;

static void StripFileName(char* path)
{
    char* slash = strrchr(path, '\\');
    if (!slash) slash = strrchr(path, '/');
    if (slash) *(slash + 1) = 0;
}

static void InitPaths()
{
    GetModuleFileNameA(nullptr, g_exeDir, MAX_PATH);
    StripFileName(g_exeDir);

    char modulePath[MAX_PATH] = {};
    if (g_selfModule && GetModuleFileNameA(g_selfModule, modulePath, MAX_PATH))
    {
        StripFileName(modulePath);
        snprintf(g_pluginDir, sizeof(g_pluginDir), "%s", modulePath);
    }
    else
    {
        snprintf(g_pluginDir, sizeof(g_pluginDir), "%s", g_exeDir);
    }
}

static std::string FindIniPath()
{
    const char* name = "ShadowOfWar_TSR.ini";
    char buf[MAX_PATH * 2];

    snprintf(buf, sizeof(buf), "%s%s", g_exeDir, name);
    if (GetFileAttributesA(buf) != INVALID_FILE_ATTRIBUTES)
        return buf;

    snprintf(buf, sizeof(buf), "%s%s", g_pluginDir, name);
    if (GetFileAttributesA(buf) != INVALID_FILE_ATTRIBUTES)
        return buf;

    snprintf(buf, sizeof(buf), "%s%s", g_exeDir, name);
    return buf;
}

static void LoadConfig(const std::string& path)
{
    auto getInt = [&](const char* section, const char* key, int def) -> int
    {
        return (int)GetPrivateProfileIntA(section, key, def, path.c_str());
    };
    auto getFloat = [&](const char* section, const char* key, float def) -> float
    {
        char buf[64] = {};
        char defBuf[64] = {};
        snprintf(defBuf, sizeof(defBuf), "%.6f", def);
        GetPrivateProfileStringA(section, key, defBuf, buf, sizeof(buf), path.c_str());
        char* end = nullptr;
        float v = strtof(buf, &end);
        if (end == buf || !std::isfinite(v))
            return def;
        return v;
    };

    g_cfg.enable         = getInt("General", "Enable", 1) != 0;
    g_cfg.bypassGameTaa  = getInt("General", "BypassGameTAA", 1) != 0;
    g_cfg.blendBase      = getFloat("General", "Blend", 0.12f);
    g_cfg.depthThreshold = getFloat("General", "DepthThreshold", 0.01f);
    g_cfg.clampExpand    = getFloat("General", "ClampExpand", 0.02f);
    g_cfg.mvSign         = getFloat("Motion", "MVSign", 1.0f);
    g_cfg.jitterSign     = getFloat("Motion", "JitterSign", 1.0f);
    g_cfg.logLevel       = getInt("Diagnostics", "LogLevel", 1);

    if (g_cfg.blendBase < 0.02f) g_cfg.blendBase = 0.02f;
    if (g_cfg.blendBase > 0.75f) g_cfg.blendBase = 0.75f;
    if (g_cfg.depthThreshold < 0.0001f) g_cfg.depthThreshold = 0.0001f;
    if (g_cfg.depthThreshold > 1.0f) g_cfg.depthThreshold = 1.0f;
    if (g_cfg.clampExpand < 0.0f) g_cfg.clampExpand = 0.0f;
    if (g_cfg.clampExpand > 1.0f) g_cfg.clampExpand = 1.0f;
    if (g_cfg.mvSign == 0.0f) g_cfg.mvSign = 1.0f;
    if (g_cfg.jitterSign == 0.0f) g_cfg.jitterSign = 1.0f;
    if (g_cfg.logLevel < 0) g_cfg.logLevel = 0;
    if (g_cfg.logLevel > 2) g_cfg.logLevel = 2;

    Log("[config] %s Enable=%d BypassGameTAA=%d Blend=%.3f DepthThreshold=%.4f ClampExpand=%.3f MVSign=%.1f JitterSign=%.1f LogLevel=%d",
        path.c_str(), g_cfg.enable, g_cfg.bypassGameTaa, g_cfg.blendBase, g_cfg.depthThreshold,
        g_cfg.clampExpand, g_cfg.mvSign, g_cfg.jitterSign, g_cfg.logLevel);
}

// ---------------------------------------------------------------------------
// CRC32 (standard zlib polynomial, same hash the community uses for DXBC)
// ---------------------------------------------------------------------------
static uint32_t Crc32(const void* data, size_t len)
{
    static const uint32_t* table = []() -> const uint32_t*
    {
        static uint32_t t[256];
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++)
        crc = (crc >> 8) ^ table[(crc ^ p[i]) & 0xFF];
    return crc ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------
static SRWLOCK g_shaderLock = SRWLOCK_INIT;
static std::unordered_map<void*, uint32_t> g_psHashes;
static std::unordered_map<void*, uint32_t> g_csHashes;
static thread_local uint32_t tl_psHash = 0;
static thread_local uint32_t tl_csHash = 0;

static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static bool g_hooksInstalled = false;

static volatile LONG g_frame = 0;
static volatile LONG g_taaDraws = 0;
static volatile LONG g_taaNoVelDraws = 0;
static volatile LONG g_swapchainDraws = 0;
static volatile LONG g_depthDispatches = 0;
static volatile LONG g_tsrDispatches = 0;
static volatile LONG g_tsrFails = 0;
static volatile LONG g_skipNoData = 0;
static volatile LONG g_psCreateLogCount = 0;
static volatile LONG g_csCreateLogCount = 0;
static volatile LONG g_drawLogCount = 0;
static volatile LONG g_drawHookLogCount = 0;
static volatile LONG g_presentLogCount = 0;
static volatile LONG g_psHookCount = 0;
static volatile LONG g_csHookCount = 0;

// Per-frame captures.
static ID3D11ShaderResourceView* g_depthSrv = nullptr;
static ID3D11ShaderResourceView* g_mvSrv = nullptr;
static DXGI_FORMAT g_depthFormat = DXGI_FORMAT_UNKNOWN;
static DXGI_FORMAT g_mvFormat = DXGI_FORMAT_UNKNOWN;
static UINT g_depthW = 0, g_depthH = 0;
static UINT g_mvW = 0, g_mvH = 0;
static bool g_depthValidThisFrame = false;
static bool g_taaSeenThisFrame = false;
static bool g_mvValidThisFrame = false;
static bool g_noVelThisFrame = false;
static bool g_jitterValidThisFrame = false;
static bool g_taaBypassedThisFrame = false;
static bool g_idsCapturedThisFrame = false;
static float g_nativeBlendScale = 1.f;
static bool g_loggedNativeTaa = false;
// Require a validated composite at this size before replacing native TAA.
static bool g_compositeReady = false;
static bool g_compositeValidatedThisFrame = false;
static JitterPhase g_jitterPhase;
static bool g_swapchainUpscaledThisFrame = false;
static float g_jitterX = 0.0f;
static float g_jitterY = 0.0f;
static UINT g_swapOutW = 0, g_swapOutH = 0;

// Constant-buffer shadow tracking (jitter and swapchain UV transform).
static SRWLOCK g_cbLock = SRWLOCK_INIT;
static std::unordered_map<void*, void*> g_mappedCbs;
struct CbShadow
{
    std::array<uint8_t, 1024> data{};
    UINT size = 0;
};
static std::unordered_map<void*, CbShadow> g_cbShadows;

static ID3D11Buffer* g_swapCbOverride = nullptr;

// t4 belongs to the game and can be reused after TAA. Snapshot its alpha
// carrier while it is bound, ping-ponging in lockstep with TSR's RGB history.
struct IdSnapshot
{
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// TSR compute resources.
struct TsrState
{
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11SamplerState* sampler = nullptr;
    ID3D11Texture2D* hist[2] = {};
    ID3D11ShaderResourceView* histSrv[2] = {};
    ID3D11UnorderedAccessView* histUav[2] = {};
    IdSnapshot ids[2];
    bool historyHasIds = false;
    float prevJitterX = 0, prevJitterY = 0;
    // Both final shaders read only SRV0.rgb; UI alpha comes from SRV1.
    // Composite the new FP16 history directly, without an RGBA8 round trip.
    bool hdr = false;
    int histRead = 0;
    UINT renderW = 0, renderH = 0, outW = 0, outH = 0;
    UINT lastSceneDescW = 0, lastSceneDescH = 0;
    UINT lastDepthW = 0, lastDepthH = 0, lastMvW = 0, lastMvH = 0;
    DXGI_FORMAT lastSceneFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT lastDepthFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT lastMvFmt = DXGI_FORMAT_UNKNOWN;
    bool compileTried = false;
    bool compileOk = false;
};
static TsrState g_tsr;
static bool g_tsrReset = true;
static LONG g_lastStatsFrame = 0;
static LONG g_tsrResetCount = 0;
static LONG g_tsrResChangeLogCount = 0;

struct TsrCB
{
    UINT RenderW, RenderH, OutW, OutH;
    float JitterX, JitterY, ResetFlag, MVSign;
    float JitterSign, BlendBase, DepthThreshold, ClampExpand;
    float MinColor, MaxColor, HasIds, NativeBlendScale;
    float PrevW, PrevH, PrevJitterX, PrevJitterY;
};

// ---------------------------------------------------------------------------
// Embedded HLSL compute shader
// ---------------------------------------------------------------------------
static const char* kTsrShaderSource = R"HLSL(
Texture2D<float4> SceneTex   : register(t0);
Texture2D<float>  DepthTex   : register(t1);
Texture2D<float2> MotionTex  : register(t2);
Texture2D<float4> HistoryTex : register(t3);
Texture2D<float4> CurrentIds : register(t4);
Texture2D<float4> PreviousIds : register(t5);
SamplerState LinearClamp     : register(s0);

cbuffer Params : register(b0)
{
    uint RenderW;
    uint RenderH;
    uint OutW;
    uint OutH;
    float JitterX;
    float JitterY;
    float ResetFlag;
    float MVSign;
    float JitterSign;
    float BlendBase;
    float DepthThreshold;
    float ClampExpand;
    float MinColor;
    float MaxColor;
    float HasIds;
    float NativeBlendScale;
    float2 PrevSize;
    float2 PrevJitter;
};

RWTexture2D<float4> HistoryOut : register(u0);

float CubicW(float t)
{
    t = abs(t);
    if (t < 1.0) return (1.5 * t - 2.5) * t * t + 1.0;
    if (t < 2.0) return ((-0.5 * t + 2.5) * t - 4.0) * t + 2.0;
    return 0.0;
}

// Catmull-Rom reconstruction; use the nearest 3x3 texels for the clamp.
float4 SpatialSample(float2 uv, out float4 cmin, out float4 cmax)
{
    float2 p = uv * float2((float)RenderW, (float)RenderH) - 0.5;
    float2 fl = floor(p);
    float2 f = p - fl;
    int2 base = int2(fl);
    int2 center = int2(floor(p + 0.5));
    int2 maxT = int2((int)RenderW - 1, (int)RenderH - 1);

    float4 acc = 0.0;
    cmin = float4(1e9, 1e9, 1e9, 1e9);
    cmax = float4(-1e9, -1e9, -1e9, -1e9);

    [unroll] for (int j = -1; j <= 2; ++j)
    {
        float wy = CubicW((float)j - f.y);
        [unroll] for (int i = -1; i <= 2; ++i)
        {
            float wx = CubicW((float)i - f.x);
            int2 tc = clamp(base + int2(i, j), int2(0, 0), maxT);
            float4 s = SceneTex.Load(int3(tc, 0));
            acc += s * (wx * wy);
            if (all(abs(tc - center) <= 1))
            {
                cmin = min(cmin, s);
                cmax = max(cmax, s);
            }
        }
    }
    return acc;
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= OutW || tid.y >= OutH)
        return;

    float2 outSize = float2((float)OutW, (float)OutH);
    float2 renderSize = float2((float)RenderW, (float)RenderH);
    float2 uvOut = (float2(tid.xy) + 0.5) / outSize;

    // Geometry is displaced in the raw image. Follow that displacement
    // for the current sample only; motion and history are jitter-free.
    float2 uvScene = uvOut + JitterSign * float2(JitterX, JitterY);
    float2 uvS = saturate(uvScene);

    float4 cmin, cmax;
    float4 cur = SpatialSample(uvScene, cmin, cmax);
    // Preserve scRGB highlights without allowing overshoot to invent them.
    cur.rgb = clamp(cur.rgb, max(MinColor, min(cmin.rgb, 0.0)), min(MaxColor, max(cmax.rgb, 1.0)));

    int2 inputPx = clamp(int2(floor(uvS * renderSize)), int2(0, 0), int2(RenderW, RenderH) - 1);
    float curDepth = DepthTex.Load(int3(inputPx, 0)).x;
    float2 mv = MotionTex.Load(int3(inputPx, 0)).xy;
    bool validDepth = curDepth >= 0.0 && curDepth <= 1.0;
    if (!validDepth) curDepth = 0.0;

    float3 result = cur.rgb;
    float2 uvHist = uvOut - MVSign * mv;
    if (ResetFlag < 0.5 && validDepth && all(uvHist >= 0.0) && all(uvHist < 1.0))
    {
        float3 hist = HistoryTex.SampleLevel(LinearClamp, uvHist, 0).rgb;
        int2 histPx = int2(floor(uvHist * outSize));
        float prevZ = HistoryTex.Load(int3(histPx, 0)).a;
        float depthError = abs(curDepth - prevZ) / max(max(curDepth, prevZ), 0.001);

        // The nearest sample alternates sides of silhouettes as jitter changes.
        // Don't discard a static edge every time this happens. Check whether
        // the previous surface is still in the current reconstruction footprint.
        float speed = length(mv * renderSize);
        if (depthError > DepthThreshold && speed < 1.0)
        {
            int2 corner = int2(floor(uvScene * renderSize - 0.5));
            [unroll] for (int k = 0; k < 4; ++k)
            {
                int2 p = clamp(corner + int2(k % 2, k / 2), int2(0, 0), int2(RenderW, RenderH) - 1);
                float z = DepthTex.Load(int3(p, 0));
                depthError = min(depthError, abs(z - prevZ) / max(max(z, prevZ), 0.001));
            }
        }
        // Native PS 8D06D556 compares t4.a * 255 with t2.a and uses
        // different accumulation rates for actors. Our history is at output
        // resolution: compare the IDs of the two corresponding raw samples,
        // never interpolate categories or assume last frame's DRS rectangle.
        float idWeight = 0.0;
        bool sameSurface = true;
        if (HasIds > 0.5)
        {
            int2 prevPx = clamp(int2(floor(uvHist * PrevSize + PrevJitter)),
                int2(0, 0), int2(PrevSize) - 1);
            float id = round(CurrentIds.Load(int3(inputPx, 0)).a * 255.0);
            float oldId = round(PreviousIds.Load(int3(prevPx, 0)).a * 255.0);
            sameSurface = id == oldId;
            // Preserve the configured static blend for scenery; use the
            // native current-frame floors for characters (player = 255) and FX.
            if (id == 96.0) idWeight = 0.5;
            else if (id >= 128.0) idWeight = saturate(NativeBlendScale * (id >= 200.0 ? 0.4 : 0.6));
        }
        if (sameSurface && depthError <= DepthThreshold && all(hist >= MinColor) && all(hist <= MaxColor))
        {
            // Favor phases where the raw sample falls close to the output
            // pixel, so the history resolves detail rather than averaging blur.
            float2 d = frac(uvScene * renderSize) - 0.5;
            float confidence = 1.5 - 3.0 * dot(d, d);
            float blend = saturate(BlendBase * max(0.25, confidence));
            blend = max(blend, idWeight);
            float3 clipped = clamp(hist, cmin.rgb - ClampExpand, cmax.rgb + ClampExpand);
            result = lerp(clipped, cur.rgb, blend);
        }
    }
    HistoryOut[tid.xy] = float4(clamp(result, MinColor, MaxColor), curDepth);
}
)HLSL";

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static const char* FormatName(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "RGBA8_SRGB";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
    case DXGI_FORMAT_R16G16_FLOAT: return "RG16F";
    case DXGI_FORMAT_R32_FLOAT: return "R32F";
    case DXGI_FORMAT_R32G32_FLOAT: return "RG32F";
    case DXGI_FORMAT_D32_FLOAT: return "D32F";
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32S8";
    case DXGI_FORMAT_R16_UNORM: return "R16U";
    case DXGI_FORMAT_R8_UNORM: return "R8U";
    case DXGI_FORMAT_R8G8_UNORM: return "RG8U";
    case DXGI_FORMAT_R8G8_SNORM: return "RG8SN";
    case DXGI_FORMAT_R16G16_SNORM: return "RG16SN";
    case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10F";
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return "R24X8";
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return "R32FX8X24";
    case DXGI_FORMAT_R32G8X24_TYPELESS: return "R32G8X24T";
    case DXGI_FORMAT_UNKNOWN: return "UNKNOWN";
    default: return "fmt?";
    }
}

static bool IsSceneView(const D3D11_SHADER_RESOURCE_VIEW_DESC& view, bool hdr)
{
    if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || view.Texture2D.MostDetailedMip != 0)
        return false;
    const DXGI_FORMAT f = view.Format;
    if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM) return true;
    return hdr && (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R11G11B10_FLOAT ||
        f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R16G16B16A16_UNORM ||
        f == DXGI_FORMAT_R32G32B32A32_FLOAT);
}

static bool IsSingleSample2D(const D3D11_TEXTURE2D_DESC& d)
{
    return d.Width > 0 && d.Height > 0 && d.SampleDesc.Count == 1;
}

static bool IsSupportedDepthFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D16_UNORM:
        return true;
    default:
        return false;
    }
}

static bool IsSupportedMvFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R32G32_FLOAT:
        return true;
    default:
        return false;
    }
}

template <typename T>
static void ReleaseComPtr(T*& p)
{
    if (p) { p->Release(); p = nullptr; }
}

static bool GetTextureDescFromResource(ID3D11Resource* res, D3D11_TEXTURE2D_DESC* out)
{
    if (!res) return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    ((ID3D11Texture2D*)res)->GetDesc(out);
    return true;
}

static bool GetCbDesc(ID3D11Resource* res, D3D11_BUFFER_DESC* out)
{
    if (!res) return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    D3D11_BUFFER_DESC bd{};
    ((ID3D11Buffer*)res)->GetDesc(&bd);
    if (!(bd.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return false;
    if (out) *out = bd;
    return true;
}

static void RecordCbShadow(ID3D11Resource* res, const void* data)
{
    D3D11_BUFFER_DESC bd{};
    if (!res || !data || !GetCbDesc(res, &bd)) return;
    UINT n = bd.ByteWidth < 1024 ? bd.ByteWidth : 1024;
    if (n < 16) return;
    AcquireSRWLockExclusive(&g_cbLock);
    CbShadow& s = g_cbShadows[(void*)res];
    if (s.size != n) s.data.fill(0);
    s.size = n;
    memcpy(s.data.data(), data, n);
    ReleaseSRWLockExclusive(&g_cbLock);
}

static bool GetCbShadow(ID3D11Resource* res, void* out, UINT bytes)
{
    if (!res || !out || bytes == 0 || bytes > 1024) return false;
    AcquireSRWLockShared(&g_cbLock);
    auto it = g_cbShadows.find((void*)res);
    bool ok = it != g_cbShadows.end() && it->second.size >= bytes;
    if (ok) memcpy(out, it->second.data.data(), bytes);
    ReleaseSRWLockShared(&g_cbLock);
    return ok;
}

// A staging read is a snapshot, not evidence that we see this buffer's
// uploads. Never cache it as an upload: that freezes jitter on missed updates.
static bool ReadCbViaStaging(ID3D11DeviceContext* ctx, ID3D11Buffer* cb, void* out, UINT bytes)
{
    if (!ctx || !cb || !out || bytes == 0 || bytes > 1024 || !g_device) return false;
    D3D11_BUFFER_DESC bd{};
    cb->GetDesc(&bd);
    if (bd.ByteWidth == 0 || bd.ByteWidth > 4096) return false;
    D3D11_BUFFER_DESC sd{};
    sd.ByteWidth = bd.ByteWidth;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* staging = nullptr;
    if (FAILED(g_device->CreateBuffer(&sd, nullptr, &staging)) || !staging) return false;
    ctx->CopyResource(staging, cb);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    bool ok = false;
    if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData)
    {
        UINT have = bd.ByteWidth < 1024 ? bd.ByteWidth : 1024;
        UINT n = bytes < have ? bytes : have;
        memcpy(out, mapped.pData, n);
        ctx->Unmap(staging, 0);
        ok = (n == bytes);
    }
    staging->Release();
    return ok;
}

static bool ReadCbData(ID3D11DeviceContext* ctx, ID3D11Buffer* cb, void* out, UINT bytes)
{
    if (!cb) return false;
    if (GetCbShadow(cb, out, bytes)) return true;
    return ReadCbViaStaging(ctx, cb, out, bytes);
}

// ---------------------------------------------------------------------------
// Vtable / IAT hooking
// ---------------------------------------------------------------------------
static bool PatchVtableSlot(void* obj, int slot, void* detour, void** original)
{
    if (!obj) return false;
    void** vtbl = *(void***)obj;
    if (!vtbl) return false;
    if (vtbl[slot] == detour) return true;
    if (*original == nullptr) *original = vtbl[slot];
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt))
    {
        Log("[hook] VirtualProtect failed vtable=%p slot=%d err=%lu", vtbl, slot, GetLastError());
        return false;
    }
    vtbl[slot] = detour;
    VirtualProtect(&vtbl[slot], sizeof(void*), oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), &vtbl[slot], sizeof(void*));
    return true;
}

static FARPROC (WINAPI* o_GetProcAddress)(HMODULE, LPCSTR) = nullptr;
static HMODULE (WINAPI* o_LoadLibraryA)(LPCSTR) = nullptr;
static HMODULE (WINAPI* o_LoadLibraryW)(LPCWSTR) = nullptr;

static bool PatchIAT(HMODULE mod, const char* funcName, void* detour, void** originalOut)
{
    if (!mod) return false;
    auto dos = (IMAGE_DOS_HEADER*)mod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto nt = (IMAGE_NT_HEADERS*)((uint8_t*)mod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    auto impDir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!impDir->VirtualAddress) return false;
    auto imp = (IMAGE_IMPORT_DESCRIPTOR*)((uint8_t*)mod + impDir->VirtualAddress);
    for (; imp->Name; imp++)
    {
        if (!imp->FirstThunk || !imp->OriginalFirstThunk) continue;
        auto iat = (IMAGE_THUNK_DATA*)((uint8_t*)mod + imp->FirstThunk);
        auto intThunk = (IMAGE_THUNK_DATA*)((uint8_t*)mod + imp->OriginalFirstThunk);
        for (; intThunk->u1.Function; intThunk++, iat++)
        {
            if (IMAGE_SNAP_BY_ORDINAL(intThunk->u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)((uint8_t*)mod + intThunk->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, funcName) == 0)
            {
                DWORD oldProt = 0;
                if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt))
                    return false;
                void* cur = (void*)iat->u1.Function;
                if (originalOut) *originalOut = cur;
                iat->u1.Function = (ULONG_PTR)detour;
                VirtualProtect(&iat->u1.Function, sizeof(void*), oldProt, &oldProt);
                Log("[iat] Patched %s (%p -> %p)", funcName, cur, detour);
                return true;
            }
        }
    }
    return false;
}

static bool PatchDelayIAT(HMODULE mod, const char* dllName, const char* funcName, void* detour, void** originalOut)
{
    if (!mod) return false;
    auto dos = (IMAGE_DOS_HEADER*)mod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto nt = (IMAGE_NT_HEADERS*)((uint8_t*)mod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    auto dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (!dir->VirtualAddress) return false;

    struct DelayDesc
    {
        DWORD attrs;
        DWORD rvaDllName;
        DWORD rvaHmod;
        DWORD rvaIAT;
        DWORD rvaINT;
        DWORD rvaBoundIAT;
        DWORD rvaUnloadIAT;
        DWORD timeStamp;
    };

    auto desc = (DelayDesc*)((uint8_t*)mod + dir->VirtualAddress);
    for (; desc->rvaDllName; desc++)
    {
        if (!(desc->attrs & 1)) continue; // only RVA-based descriptors are expected
        const char* name = (const char*)mod + desc->rvaDllName;
        if (_stricmp(name, dllName) != 0) continue;

        auto iat = (IMAGE_THUNK_DATA*)((uint8_t*)mod + desc->rvaIAT);
        auto intThunk = (IMAGE_THUNK_DATA*)((uint8_t*)mod + desc->rvaINT);
        for (; intThunk->u1.Function; intThunk++, iat++)
        {
            if (IMAGE_SNAP_BY_ORDINAL(intThunk->u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)((uint8_t*)mod + intThunk->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, funcName) == 0)
            {
                DWORD oldProt = 0;
                if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt))
                    return false;
                void* cur = (void*)iat->u1.Function;
                if (originalOut) *originalOut = cur;
                iat->u1.Function = (ULONG_PTR)detour;
                VirtualProtect(&iat->u1.Function, sizeof(void*), oldProt, &oldProt);
                Log("[delay-iat] Patched %s!%s (%p -> %p)", dllName, funcName, cur, detour);
                return true;
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// TSR compute resources
// ---------------------------------------------------------------------------
typedef HRESULT (WINAPI* PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
    ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

static bool CompileTsrShader()
{
    if (g_tsr.compileTried)
        return g_tsr.compileOk;
    g_tsr.compileTried = true;

    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    if (!compiler)
    {
        char sysDir[MAX_PATH] = {};
        GetSystemDirectoryA(sysDir, MAX_PATH);
        std::string path = std::string(sysDir) + "\\d3dcompiler_47.dll";
        compiler = LoadLibraryA(path.c_str());
    }
    if (!compiler)
    {
        Log("[tsr] failed to load d3dcompiler_47.dll");
        return false;
    }

    auto compile = (PFN_D3DCompile)GetProcAddress(compiler, "D3DCompile");
    if (!compile)
    {
        Log("[tsr] D3DCompile export not found");
        return false;
    }

    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = compile(kTsrShaderSource, strlen(kTsrShaderSource), "ShadowOfWar_TSR",
        nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors);
    if (FAILED(hr) || !code)
    {
        if (errors && errors->GetBufferPointer())
            Log("[tsr] shader compile failed hr=0x%08X: %s", (unsigned)hr, (const char*)errors->GetBufferPointer());
        else
            Log("[tsr] shader compile failed hr=0x%08X", (unsigned)hr);
        if (errors) errors->Release();
        return false;
    }

    hr = g_device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_tsr.cs);
    code->Release();
    if (errors) errors->Release();
    if (FAILED(hr) || !g_tsr.cs)
    {
        Log("[tsr] CreateComputeShader failed hr=0x%08X", (unsigned)hr);
        ReleaseComPtr(g_tsr.cs);
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(TsrCB);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = g_device->CreateBuffer(&cbd, nullptr, &g_tsr.cb);
    if (FAILED(hr) || !g_tsr.cb)
    {
        Log("[tsr] CreateBuffer failed hr=0x%08X", (unsigned)hr);
        ReleaseComPtr(g_tsr.cs);
        ReleaseComPtr(g_tsr.cb);
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    hr = g_device->CreateSamplerState(&sd, &g_tsr.sampler);
    if (FAILED(hr) || !g_tsr.sampler)
    {
        Log("[tsr] CreateSamplerState failed hr=0x%08X", (unsigned)hr);
        ReleaseComPtr(g_tsr.cs);
        ReleaseComPtr(g_tsr.cb);
        ReleaseComPtr(g_tsr.sampler);
        return false;
    }

    g_tsr.compileOk = true;
    Log("[tsr] compute shader compiled (%zu bytes HLSL, cs_5_0)", strlen(kTsrShaderSource));
    return true;
}

static void ReleaseIds(IdSnapshot& ids)
{
    ReleaseComPtr(ids.srv);
    ReleaseComPtr(ids.tex);
    ids = {};
}

static void ReleaseTsrTextures()
{
    g_idsCapturedThisFrame = false;
    g_tsr.historyHasIds = false;
    for (int i = 0; i < 2; i++)
    {
        ReleaseIds(g_tsr.ids[i]);
        ReleaseComPtr(g_tsr.histUav[i]);
        ReleaseComPtr(g_tsr.histSrv[i]);
        ReleaseComPtr(g_tsr.hist[i]);
    }
    g_tsr.outW = g_tsr.outH = 0;
    g_tsr.renderW = g_tsr.renderH = 0;
    g_tsr.lastSceneDescW = g_tsr.lastSceneDescH = 0;
    g_tsr.lastDepthW = g_tsr.lastDepthH = 0;
    g_tsr.lastMvW = g_tsr.lastMvH = 0;
    g_tsr.lastSceneFmt = DXGI_FORMAT_UNKNOWN;
    g_tsr.lastDepthFmt = DXGI_FORMAT_UNKNOWN;
    g_tsr.lastMvFmt = DXGI_FORMAT_UNKNOWN;
}

static void ReleaseTsrAll()
{
    ReleaseTsrTextures();
    ReleaseComPtr(g_tsr.cs);
    ReleaseComPtr(g_tsr.cb);
    ReleaseComPtr(g_tsr.sampler);
    ReleaseComPtr(g_swapCbOverride);
    g_tsr.compileOk = false;
    g_tsr.compileTried = false;
    g_tsr.renderW = g_tsr.renderH = g_tsr.outW = g_tsr.outH = 0;
}

static bool CreateTsrTextures(UINT outW, UINT outH)
{
    ReleaseTsrTextures();

    for (int i = 0; i < 2; i++)
    {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = outW;
        d.Height = outH;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        HRESULT hr = g_device->CreateTexture2D(&d, nullptr, &g_tsr.hist[i]);
        if (FAILED(hr) || !g_tsr.hist[i] ||
            FAILED(hr = g_device->CreateShaderResourceView(g_tsr.hist[i], nullptr, &g_tsr.histSrv[i])) ||
            FAILED(hr = g_device->CreateUnorderedAccessView(g_tsr.hist[i], nullptr, &g_tsr.histUav[i])))
        {
            Log("[tsr] history texture create failed hr=0x%08X", (unsigned)hr);
            ReleaseTsrTextures();
            return false;
        }
    }

    g_tsr.outW = outW;
    g_tsr.outH = outH;
    g_tsr.histRead = 0;
    g_tsrReset = true;
    Log("[tsr] output resources created: %ux%u", outW, outH);
    return true;
}

static bool EnsureTsrResources(UINT outW, UINT outH)
{
    if (!g_device || !g_context)
        return false;
    if (!CompileTsrShader())
        return false;
    if (!g_swapCbOverride)
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 256;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_device->CreateBuffer(&bd, nullptr, &g_swapCbOverride)) || !g_swapCbOverride)
        {
            Log("[tsr] swapchain constant buffer override create failed");
            return false;
        }
    }
    if (g_tsr.outW == outW && g_tsr.outH == outH && g_tsr.hist[0] && g_tsr.hist[1] &&
        g_tsr.histSrv[0] && g_tsr.histSrv[1] && g_tsr.histUav[0] && g_tsr.histUav[1])
        return true;
    return CreateTsrTextures(outW, outH);
}

static bool RunTsr(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* sceneSrv,
    ID3D11ShaderResourceView* depthSrv, ID3D11ShaderResourceView* mvSrv,
    UINT renderW, UINT renderH, UINT outW, UINT outH, bool reset)
{
    if (!g_tsr.compileOk || !g_tsr.cs || !g_tsr.cb || !g_tsr.sampler)
        return false;

    const int writeIdx = g_tsr.histRead ^ 1;
    ID3D11ShaderResourceView* histSrv = g_tsr.histSrv[g_tsr.histRead];

    // Save compute state.
    ID3D11ComputeShader* savedCs = nullptr;
    ctx->CSGetShader(&savedCs, nullptr, nullptr);
    ID3D11ShaderResourceView* savedSrvs[6] = {};
    ctx->CSGetShaderResources(0, 6, savedSrvs);
    ID3D11UnorderedAccessView* savedUav = nullptr;
    ctx->CSGetUnorderedAccessViews(0, 1, &savedUav);
    ID3D11Buffer* savedCb = nullptr;
    ctx->CSGetConstantBuffers(0, 1, &savedCb);
    ID3D11SamplerState* savedSampler = nullptr;
    ctx->CSGetSamplers(0, 1, &savedSampler);

    // Bind our pipeline.
    ctx->CSSetShader(g_tsr.cs, nullptr, 0);
    const bool compareIds = !reset && g_idsCapturedThisFrame && g_tsr.historyHasIds;
    ID3D11ShaderResourceView* srvs[6] = { sceneSrv, depthSrv, mvSrv, histSrv,
        compareIds ? g_tsr.ids[writeIdx].srv : nullptr,
        compareIds ? g_tsr.ids[g_tsr.histRead].srv : nullptr };
    ctx->CSSetShaderResources(0, 6, srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, &g_tsr.histUav[writeIdx], nullptr);
    ctx->CSSetConstantBuffers(0, 1, &g_tsr.cb);
    ctx->CSSetSamplers(0, 1, &g_tsr.sampler);

    // Upload constants.
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const bool mappedOk = SUCCEEDED(ctx->Map(g_tsr.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
    if (mappedOk)
    {
        TsrCB cb{};
        cb.RenderW = renderW;
        cb.RenderH = renderH;
        cb.OutW = outW;
        cb.OutH = outH;
        float jitterUvX = 0.0f, jitterUvY = 0.0f;
        if (g_taaBypassedThisFrame)
        {
            // Only raw frames need projection compensation. Native TAA
            // output is already resolved, including in BypassGameTAA=0 mode.
            jitterUvX = g_jitterX / (float)renderW;
            jitterUvY = g_jitterY / (float)renderH;
        }
        cb.JitterX = jitterUvX;
        cb.JitterY = jitterUvY;
        cb.ResetFlag = reset ? 1.0f : 0.0f;
        cb.MVSign = g_cfg.mvSign;
        cb.JitterSign = g_cfg.jitterSign;
        cb.BlendBase = g_cfg.blendBase;
        cb.DepthThreshold = g_cfg.depthThreshold;
        cb.ClampExpand = g_cfg.clampExpand;
        cb.MinColor = g_tsr.hdr ? -65504.f : 0.f;
        cb.MaxColor = g_tsr.hdr ? 65504.f : 1.f;
        cb.HasIds = compareIds ? 1.f : 0.f;
        cb.NativeBlendScale = g_nativeBlendScale;
        cb.PrevW = (float)g_tsr.renderW;
        cb.PrevH = (float)g_tsr.renderH;
        cb.PrevJitterX = g_tsr.prevJitterX;
        cb.PrevJitterY = g_tsr.prevJitterY;
        g_tsr.prevJitterX = jitterUvX * renderW * cb.JitterSign;
        g_tsr.prevJitterY = jitterUvY * renderH * cb.JitterSign;
        memcpy(mapped.pData, &cb, sizeof(cb));
        ctx->Unmap(g_tsr.cb, 0);
        InterlockedIncrement(&g_tsrDispatches);
        ctx->Dispatch((outW + 7) / 8, (outH + 7) / 8, 1);
    }
    else
    {
        Log("[tsr] Map CB failed");
    }

    // Restore compute state.
    ctx->CSSetShaderResources(0, 6, savedSrvs);
    ctx->CSSetUnorderedAccessViews(0, 1, &savedUav, nullptr);
    ctx->CSSetConstantBuffers(0, 1, &savedCb);
    ctx->CSSetSamplers(0, 1, &savedSampler);
    ctx->CSSetShader(savedCs, nullptr, 0);

    for (auto* s : savedSrvs) if (s) s->Release();
    ReleaseComPtr(savedUav);
    if (savedCb) savedCb->Release();
    if (savedSampler) savedSampler->Release();
    if (savedCs) savedCs->Release();

    if (!mappedOk)
        return false;

    g_tsr.histRead = writeIdx;
    g_tsr.historyHasIds = g_idsCapturedThisFrame;
    return true;
}

// ---------------------------------------------------------------------------
// D3D11 context hooks
// ---------------------------------------------------------------------------
static HRESULT (STDMETHODCALLTYPE* o_CreatePixelShader)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**) = nullptr;
static HRESULT (STDMETHODCALLTYPE* o_CreateComputeShader)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11ComputeShader**) = nullptr;

static void (STDMETHODCALLTYPE* o_PSSetShader)(ID3D11DeviceContext*, ID3D11PixelShader*, ID3D11ClassInstance* const*, UINT) = nullptr;
static void (STDMETHODCALLTYPE* o_CSSetShader)(ID3D11DeviceContext*, ID3D11ComputeShader*, ID3D11ClassInstance* const*, UINT) = nullptr;
static void (STDMETHODCALLTYPE* o_Draw)(ID3D11DeviceContext*, UINT, UINT) = nullptr;
static void (STDMETHODCALLTYPE* o_DrawIndexed)(ID3D11DeviceContext*, UINT, UINT, INT) = nullptr;
static void (STDMETHODCALLTYPE* o_DrawInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT) = nullptr;
static void (STDMETHODCALLTYPE* o_DrawIndexedInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT) = nullptr;
static void (STDMETHODCALLTYPE* o_Dispatch)(ID3D11DeviceContext*, UINT, UINT, UINT) = nullptr;
static void (STDMETHODCALLTYPE* o_UpdateSubresource)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT) = nullptr;
static HRESULT (STDMETHODCALLTYPE* o_Map)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*) = nullptr;
static void (STDMETHODCALLTYPE* o_Unmap)(ID3D11DeviceContext*, ID3D11Resource*, UINT) = nullptr;

static void GetStreamSRVDesc(ID3D11ShaderResourceView* srv, ID3D11Resource** outRes, D3D11_TEXTURE2D_DESC* outDesc)
{
    *outRes = nullptr;
    memset(outDesc, 0, sizeof(*outDesc));
    if (!srv) return;
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (!res) return;
    if (GetTextureDescFromResource(res, outDesc))
        *outRes = res; // keeps the reference
    else
        res->Release();
}

static bool CopyResourceToTaaOutput(ID3D11DeviceContext* ctx, ID3D11Resource* src, ID3D11RenderTargetView* rtv, uint32_t psHash)
{
    if (!src || !rtv) return false;
    ID3D11Resource* dst = nullptr;
    rtv->GetResource(&dst);
    if (!dst) return false;

    D3D11_TEXTURE2D_DESC sd{}, dd{};
    bool ok = GetTextureDescFromResource(src, &sd) && GetTextureDescFromResource(dst, &dd);
    if (!ok || src == dst || sd.Width != dd.Width || sd.Height != dd.Height || sd.Format != dd.Format ||
        sd.MipLevels != dd.MipLevels || sd.ArraySize != dd.ArraySize ||
        sd.SampleDesc.Count != dd.SampleDesc.Count || sd.SampleDesc.Quality != dd.SampleDesc.Quality)
    {
        static bool warned = false;
        LogOnce(warned, "[taa] bypass skipped: src/dst mismatch src=%ux%u %s dst=%ux%u %s ps=0x%08X",
            sd.Width, sd.Height, FormatName(sd.Format), dd.Width, dd.Height, FormatName(dd.Format), psHash);
        dst->Release();
        return false;
    }

    ID3D11RenderTargetView* savedRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* savedDsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRtvs, &savedDsv);
    UINT rtvCount = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
        if (savedRtvs[i]) rtvCount = i + 1;

    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ctx->CopyResource(dst, src);
    ctx->OMSetRenderTargets(rtvCount, rtvCount ? savedRtvs : nullptr, savedDsv);

    for (auto* r : savedRtvs) if (r) r->Release();
    if (savedDsv) savedDsv->Release();
    dst->Release();
    return true;
}

// ---------------------------------------------------------------------------
// TAA pass
// ---------------------------------------------------------------------------
static bool CaptureRenderIds(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* view,
    const D3D11_TEXTURE2D_DESC& scene)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    if (view) view->GetDesc(&vd);
    DXGI_FORMAT format = vd.Format;
    // sRGB views use the same unmodified alpha byte. Copy into the matching
    // UNORM family so the snapshot works with typeless game allocations too.
    if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) format = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (vd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || vd.Texture2D.MostDetailedMip != 0 ||
        (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM))
    {
        static bool warned = false;
        LogOnce(warned, "[taa] render IDs unavailable (t4 format=%d); using depth, motion and color", (int)vd.Format);
        return false;
    }

    ID3D11Resource* source = nullptr;
    D3D11_TEXTURE2D_DESC d{};
    GetStreamSRVDesc(view, &source, &d);
    if (!source || !IsSingleSample2D(d) || d.Width != scene.Width || d.Height != scene.Height)
    {
        static bool warned = false;
        LogOnce(warned, "[taa] render ID extent mismatch t4=%ux%u scene=%ux%u; using depth, motion and color",
            d.Width, d.Height, scene.Width, scene.Height);
        ReleaseComPtr(source);
        return false;
    }
    auto& ids = g_tsr.ids[g_tsr.histRead ^ 1];
    if (ids.width != d.Width || ids.height != d.Height || ids.format != format)
    {
        ReleaseIds(ids);
        D3D11_TEXTURE2D_DESC copy{};
        copy.Width = d.Width;
        copy.Height = d.Height;
        copy.MipLevels = copy.ArraySize = copy.SampleDesc.Count = 1;
        copy.Format = format;
        copy.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = g_device->CreateTexture2D(&copy, nullptr, &ids.tex);
        if (SUCCEEDED(hr)) hr = g_device->CreateShaderResourceView(ids.tex, nullptr, &ids.srv);
        if (FAILED(hr))
        {
            static bool warned = false;
            LogOnce(warned, "[taa] render ID snapshot failed hr=0x%08X", (unsigned)hr);
            ReleaseIds(ids);
            source->Release();
            return false;
        }
        ids.width = d.Width;
        ids.height = d.Height;
        ids.format = format;
        Log("[taa] render ID snapshot t4.a %ux%u format=%d blendScale=%.3f",
            d.Width, d.Height, (int)format, g_nativeBlendScale);
    }
    ctx->CopySubresourceRegion(ids.tex, 0, 0, 0, 0, source, 0, nullptr);
    source->Release();
    return true;
}

static bool HandleTaaDraw(ID3D11DeviceContext* ctx, uint32_t psHash)
{
    const bool hasVel = (psHash == kHashTaa);
    if (hasVel) InterlockedIncrement(&g_taaDraws);
    else InterlockedIncrement(&g_taaNoVelDraws);
    if (ctx != g_context) return false;
    if (!g_cfg.enable)
    {
        LogOnce(g_loggedNativeTaa, "[taa] native TAA draw passed through (ps=0x%08X)", psHash);
        return false;
    }

    ID3D11ShaderResourceView* srvs[2] = {};
    ctx->PSGetShaderResources(0, 2, srvs);
    ID3D11RenderTargetView* rtv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);

    ID3D11Resource* sceneRes = nullptr;
    D3D11_TEXTURE2D_DESC sceneDesc{};
    if (hasVel)
    {
        GetStreamSRVDesc(srvs[1], &sceneRes, &sceneDesc);
        // Transfer the motion-vector SRV to our per-frame capture.
        if (g_mvSrv) g_mvSrv->Release();
        g_mvSrv = srvs[0];
        srvs[0] = nullptr;
        g_mvValidThisFrame = false;
        if (g_mvSrv)
        {
            ID3D11Resource* mvRes = nullptr;
            D3D11_TEXTURE2D_DESC mvd{};
            D3D11_SHADER_RESOURCE_VIEW_DESC mvsd{};
            g_mvSrv->GetDesc(&mvsd);
            g_mvSrv->GetResource(&mvRes);
            if (mvRes && GetTextureDescFromResource(mvRes, &mvd))
            {
                g_mvFormat = mvsd.Format;
                g_mvW = mvd.Width;
                g_mvH = mvd.Height;
                g_mvValidThisFrame = IsSingleSample2D(mvd) &&
                    mvsd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
                    IsSupportedMvFormat(mvsd.Format);
                if (!g_mvValidThisFrame)
                {
                    static bool loggedMv = false;
                    LogOnce(loggedMv, "[tsr] unsupported motion-vector texture %ux%u viewFmt=%d viewDim=%d samples=%u",
                        mvd.Width, mvd.Height, (int)mvsd.Format, (int)mvsd.ViewDimension, mvd.SampleDesc.Count);
                }
            }
            if (mvRes) mvRes->Release();
        }
    }
    else
    {
        GetStreamSRVDesc(srvs[0], &sceneRes, &sceneDesc);
        if (g_mvSrv) { g_mvSrv->Release(); g_mvSrv = nullptr; }
        g_mvFormat = DXGI_FORMAT_UNKNOWN;
        g_mvW = g_mvH = 0;
        g_mvValidThisFrame = false;
    }

    g_taaSeenThisFrame = true;
    g_noVelThisFrame = !hasVel;

    g_jitterValidThisFrame = false;
    g_jitterX = g_jitterY = 0;
    if (hasVel && g_cfg.bypassGameTaa)
    {
        ID3D11Buffer* cb0 = nullptr;
        ctx->PSGetConstantBuffers(0, 1, &cb0);
        if (cb0)
        {
            float f[34 * 4] = {};
            if (ReadCbData(ctx, cb0, f, sizeof(f)))
            {
                const float scale = f[31 * 4 + 2];
                g_nativeBlendScale = std::isfinite(scale) && scale > 0.f ? scale : 1.f;
                bool discontinuity = false;
                g_jitterValidThisFrame = g_jitterPhase.Decode(f[31 * 4], f[31 * 4 + 1],
                    g_jitterX, g_jitterY, discontinuity);
                if (discontinuity)
                {
                    g_jitterValidThisFrame = false;
                    g_tsrReset = true;
                }

                if (g_cfg.logLevel >= 2)
                {
                    static float lastF[8] = {};
                    static volatile LONG cbLogCount = 0;
                    const float curF[8] = { f[31 * 4 + 0], f[31 * 4 + 1], f[32 * 4 + 0], f[32 * 4 + 1],
                                            f[32 * 4 + 2], f[32 * 4 + 3], f[33 * 4 + 0], f[33 * 4 + 1] };
                    bool changed = false;
                    for (int i = 0; i < 8; i++) if (curF[i] != lastF[i]) changed = true;
                    if (changed && InterlockedIncrement(&cbLogCount) <= 120)
                    {
                        memcpy(lastF, curF, sizeof(curF));
                        float cb2_22[4] = {};
                        ID3D11Buffer* cb2 = nullptr;
                        ctx->PSGetConstantBuffers(2, 1, &cb2);
                        if (cb2)
                        {
                            uint8_t c2[23 * 16] = {};
                            if (ReadCbData(ctx, cb2, c2, sizeof(c2)))
                                memcpy(cb2_22, c2 + 22 * 16, sizeof(cb2_22));
                            cb2->Release();
                        }
                        Log("[taa-cb] f=%ld scene=%ux%u delta=(%.4f,%.4f) cb32=(%.3f,%.3f,%.6f,%.6f) cb33=(%.3f,%.3f) cb2_22=(%.4f,%.4f,%.4f,%.4f)",
                            g_frame, sceneDesc.Width, sceneDesc.Height, curF[0], curF[1], curF[2], curF[3], curF[4], curF[5],
                            curF[6], curF[7], cb2_22[0], cb2_22[1], cb2_22[2], cb2_22[3]);
                    }
                }
            }
            cb0->Release();
        }
    }

    // Never skip the game's resolve just because a compute shader compiled.
    // The preceding frame must have confirmed the composite and allocated
    // output/history, and this frame's raw inputs must cover the same extent.
    const bool canBypass = g_cfg.bypassGameTaa && hasVel && g_compositeReady &&
        g_depthValidThisFrame && g_mvValidThisFrame && g_jitterValidThisFrame &&
        IsSingleSample2D(sceneDesc) && sceneDesc.Width == g_tsr.lastSceneDescW &&
        sceneDesc.Height == g_tsr.lastSceneDescH && g_depthW >= sceneDesc.Width &&
        g_depthH >= sceneDesc.Height && g_mvW >= sceneDesc.Width && g_mvH >= sceneDesc.Height &&
        sceneDesc.Width <= g_tsr.outW && sceneDesc.Height <= g_tsr.outH &&
        g_tsr.outW == g_swapOutW && g_tsr.outH == g_swapOutH;
    const bool skipped = canBypass && CopyResourceToTaaOutput(ctx, sceneRes, rtv, psHash);
    g_taaBypassedThisFrame = skipped;
    g_idsCapturedThisFrame = false;
    if (skipped)
    {
        ID3D11ShaderResourceView* ids = nullptr;
        ctx->PSGetShaderResources(4, 1, &ids);
        g_idsCapturedThisFrame = CaptureRenderIds(ctx, ids, sceneDesc);
        ReleaseComPtr(ids);
    }
    if (g_cfg.logLevel >= 2)
        Log("[taa] f=%ld ps=0x%08X scene=%ux%u fmt=%d jitter=(%.4f,%.4f) valid=%d bypass=%d",
            g_frame, psHash, sceneDesc.Width, sceneDesc.Height, (int)sceneDesc.Format,
            g_jitterX, g_jitterY, g_jitterValidThisFrame, skipped);

    for (auto* s : srvs) if (s) s->Release();
    if (sceneRes) sceneRes->Release();
    if (rtv) rtv->Release();
    return skipped;
}

// ---------------------------------------------------------------------------
// Swapchain pass
// ---------------------------------------------------------------------------
struct SwapchainOverride
{
    bool active = false;
    ID3D11ShaderResourceView* originalSrv0 = nullptr;
    bool cbOverridden = false;
    ID3D11Buffer* originalCb0 = nullptr;
};

// While our full-resolution output is bound in place of the low-res scene SRV,
// the swapchain shader must sample it with identity UVs instead of the game's
// DRS TexCoordScale0/MaxTexCoord0 transform.
static bool ApplySwapCbOverride(ID3D11DeviceContext* ctx, ID3D11Buffer*& psCb0, const float* cbBytes,
    UINT outW, UINT outH, SwapchainOverride& ov)
{
    if (!ctx || !psCb0 || !cbBytes || !g_swapCbOverride) return false;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(g_swapCbOverride, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
        return false;
    float f[64] = {};
    memcpy(f, cbBytes, 48);
    f[0] = 1.0f; f[1] = 1.0f;  // TexCoordScale0
    f[2] = 1.0f; f[3] = 1.0f;  // MaxTexCoord0
    f[6] = (float)outW; f[7] = (float)outH; // RenderResolution
    memcpy(mapped.pData, f, sizeof(f));
    ctx->Unmap(g_swapCbOverride, 0);
    ov.originalCb0 = psCb0; // transfer ownership of the reference from PSGetConstantBuffers
    psCb0 = nullptr;
    ctx->PSSetConstantBuffers(0, 1, &g_swapCbOverride);
    ov.cbOverridden = true;
    return true;
}

static bool HandleSwapchainDraw(ID3D11DeviceContext* ctx, uint32_t psHash, int drawKind, SwapchainOverride& ov)
{
    InterlockedIncrement(&g_swapchainDraws);
    if (!g_cfg.enable || ctx != g_context) return false;

    ID3D11ShaderResourceView* srvs[2] = {};
    ctx->PSGetShaderResources(0, 2, srvs);
    ID3D11RenderTargetView* rtv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, nullptr);

    bool result = false;
    bool markResetOnSkip = false;
    ID3D11Resource* sceneRes = nullptr;
    ID3D11Resource* uiRes = nullptr;
    ID3D11Resource* outRes = nullptr;
    D3D11_TEXTURE2D_DESC sceneDesc{}, uiDesc{}, outDesc{};
    ID3D11ShaderResourceView* mvSrvToBind = nullptr;
    ID3D11Buffer* psCb0 = nullptr;
    float psCbBytes[12] = {};
    bool haveSwapCb = false;
    float texScaleU = 1.0f, texScaleV = 1.0f, maxU = 1.0f, maxV = 1.0f;
    float cbRenderW = 0.0f, cbRenderH = 0.0f, cbSwapW = 0.0f, cbSwapH = 0.0f;
    UINT renderW = 0, renderH = 0;
    bool needSwapCbOverride = false;
    bool texScaleValid = false;

    GetStreamSRVDesc(srvs[0], &sceneRes, &sceneDesc);
    GetStreamSRVDesc(srvs[1], &uiRes, &uiDesc);
    if (rtv) rtv->GetResource(&outRes);
    if (outRes) GetTextureDescFromResource(outRes, &outDesc);

    const bool hdrShader = (psHash == kHashSwapchainA);
    D3D11_SHADER_RESOURCE_VIEW_DESC sceneView{};
    if (srvs[0]) srvs[0]->GetDesc(&sceneView);

    static bool loggedInputs[2] = {};
    if (g_cfg.logLevel >= 2 || (g_taaSeenThisFrame && !g_noVelThisFrame && !loggedInputs[hdrShader]))
    {
        if (g_taaSeenThisFrame && !g_noVelThisFrame) loggedInputs[hdrShader] = true;
        Log("[swap-pass] f=%ld ps=0x%08X kind=%d scene=%ux%u %s ui=%ux%u %s out=%ux%u %s taa=%d depth=%d mv=%d jitter=%d",
            g_frame, psHash, drawKind, sceneDesc.Width, sceneDesc.Height, FormatName(sceneView.Format),
            uiDesc.Width, uiDesc.Height, FormatName(uiDesc.Format),
            outDesc.Width, outDesc.Height, FormatName(outDesc.Format),
            g_taaSeenThisFrame, g_depthValidThisFrame, g_mvValidThisFrame, g_jitterValidThisFrame);
    }

    if (g_tsr.hdr != hdrShader)
    {
        g_tsr.hdr = hdrShader;
        g_tsrReset = true;
        g_compositeValidatedThisFrame = false;
        if (g_swapchainUpscaledThisFrame) goto cleanup;
    }

    if (!sceneRes || !outRes || !IsSingleSample2D(sceneDesc) || !IsSingleSample2D(outDesc))
    {
        markResetOnSkip = true;
        goto cleanup;
    }

    ctx->PSGetConstantBuffers(0, 1, &psCb0);
    // HDR has only c0 (scene scale/bounds) and c1 (UI gamma/brightness).
    // Requiring the SDR c2 register would silently reject the HDR pass.
    haveSwapCb = psCb0 && ReadCbData(ctx, psCb0, psCbBytes, hdrShader ? 32 : sizeof(psCbBytes));
    if (haveSwapCb)
    {
        const float* f = psCbBytes;
        texScaleU = f[0]; texScaleV = f[1];
        maxU = f[2]; maxV = f[3];
        cbRenderW = f[6]; cbRenderH = f[7];
        cbSwapW = f[8]; cbSwapH = f[9];
    }
    if (g_cfg.logLevel >= 2)
    {
        static float lastCb[8] = {};
        static volatile LONG swapCbLogCount = 0;
        float curCb[8] = { texScaleU, texScaleV, maxU, maxV, cbRenderW, cbRenderH, cbSwapW, cbSwapH };
        bool changed = false;
        for (int i = 0; i < 8; i++) if (curCb[i] != lastCb[i]) changed = true;
        if (changed && InterlockedIncrement(&swapCbLogCount) <= 120)
        {
            memcpy(lastCb, curCb, sizeof(curCb));
            Log("[swap-cb] f=%ld sceneDesc=%ux%u texScale=(%.4f,%.4f) max=(%.5f,%.5f) render=(%.1f,%.1f) swap=(%.1f,%.1f)",
                g_frame, sceneDesc.Width, sceneDesc.Height, texScaleU, texScaleV, maxU, maxV,
                cbRenderW, cbRenderH, cbSwapW, cbSwapH);
        }
    }

    // Under dynamic resolution the scene/depth/MV textures stay allocated at
    // the Scaled Resolution, while the active image is rendered 1:1 in the
    // top-left sub-rect scaled by TexCoordScale0 (e.g. 1280/1920 = 0.6667).
    renderW = sceneDesc.Width;
    renderH = sceneDesc.Height;
    texScaleValid = haveSwapCb && std::isfinite(texScaleU) && std::isfinite(texScaleV) &&
        texScaleU > 0.01f && texScaleV > 0.01f && texScaleU <= 1.05f && texScaleV <= 1.05f;
    if (texScaleValid)
    {
        long aw = lroundf(texScaleU * (float)sceneDesc.Width);
        long ah = lroundf(texScaleV * (float)sceneDesc.Height);
        if (aw < 16) aw = 16;
        if (ah < 16) ah = 16;
        if (aw > (long)sceneDesc.Width) aw = sceneDesc.Width;
        if (ah > (long)sceneDesc.Height) ah = sceneDesc.Height;
        renderW = (UINT)aw;
        renderH = (UINT)ah;
    }
    needSwapCbOverride = haveSwapCb && std::isfinite(texScaleU) && std::isfinite(texScaleV) &&
        (fabsf(texScaleU - 1.0f) > 1e-3f || fabsf(texScaleV - 1.0f) > 1e-3f);

    if (g_swapchainUpscaledThisFrame)
    {
        // Another draw of the swapchain shader in the same frame: reuse the
        // upscaled result without advancing history or dispatching TSR again.
        if (g_compositeValidatedThisFrame && texScaleValid && outDesc.Width == g_tsr.outW && outDesc.Height == g_tsr.outH)
        {
            if (needSwapCbOverride && !ApplySwapCbOverride(ctx, psCb0, psCbBytes, outDesc.Width, outDesc.Height, ov))
                goto cleanup;
            ov.originalSrv0 = srvs[0];
            if (ov.originalSrv0) ov.originalSrv0->AddRef();
            ov.active = true;
            ctx->PSSetShaderResources(0, 1, &g_tsr.histSrv[g_tsr.histRead]);
            result = true;
        }
        goto cleanup;
    }

    if (!g_taaSeenThisFrame || !g_depthValidThisFrame || !g_mvValidThisFrame || g_noVelThisFrame)
    {
        InterlockedIncrement(&g_skipNoData);
        markResetOnSkip = true;
        goto cleanup;
    }

    if (!haveSwapCb || !texScaleValid)
    {
        static bool loggedSwapCb = false;
        LogOnce(loggedSwapCb, "[tsr] swapchain constants unavailable/invalid (texScale=%.4f,%.4f); passing through",
            texScaleU, texScaleV);
        markResetOnSkip = true;
        goto cleanup;
    }

    if (!IsSceneView(sceneView, hdrShader))
    {
        static bool loggedFmt = false;
        LogOnce(loggedFmt, "[tsr] unsupported scene format %s(%d) at swapchain pass; passing through",
            FormatName(sceneView.Format), (int)sceneView.Format);
        markResetOnSkip = true;
        goto cleanup;
    }

    if (renderW > outDesc.Width || renderH > outDesc.Height)
    {
        static bool loggedSuper = false;
        LogOnce(loggedSuper, "[tsr] render %ux%u exceeds output %ux%u (supersampling); passing through",
            renderW, renderH, outDesc.Width, outDesc.Height);
        markResetOnSkip = true;
        goto cleanup;
    }

    if (!g_depthSrv || !srvs[0] || !IsSupportedDepthFormat(g_depthFormat) ||
        !g_mvSrv || !IsSupportedMvFormat(g_mvFormat) ||
        g_depthW < renderW || g_depthH < renderH || g_mvW < renderW || g_mvH < renderH)
    {
        markResetOnSkip = true;
        goto cleanup;
    }

    mvSrvToBind = g_mvSrv;

    if (!EnsureTsrResources(outDesc.Width, outDesc.Height))
    {
        InterlockedIncrement(&g_tsrFails);
        markResetOnSkip = true;
        goto cleanup;
    }

    // Warm up on native TAA after enabling, a resize or an unsupported pass.
    // Never mix already-resolved frames into raw-frame temporal history.
    if (g_cfg.bypassGameTaa && !g_taaBypassedThisFrame)
    {
        g_tsr.lastSceneDescW = sceneDesc.Width;
        g_tsr.lastSceneDescH = sceneDesc.Height;
        g_compositeValidatedThisFrame = true;
        markResetOnSkip = true;
        goto cleanup;
    }

    if (needSwapCbOverride && !ApplySwapCbOverride(ctx, psCb0, psCbBytes, outDesc.Width, outDesc.Height, ov))
    {
        InterlockedIncrement(&g_tsrFails);
        markResetOnSkip = true;
        goto cleanup;
    }

    {
        const bool descChanged = g_tsr.lastDepthW != 0 &&
            (g_tsr.lastSceneDescW != sceneDesc.Width || g_tsr.lastSceneDescH != sceneDesc.Height ||
             g_tsr.lastDepthW != g_depthW || g_tsr.lastDepthH != g_depthH ||
             g_tsr.lastMvW != g_mvW || g_tsr.lastMvH != g_mvH ||
             g_tsr.lastSceneFmt != sceneView.Format ||
             g_tsr.lastDepthFmt != g_depthFormat || g_tsr.lastMvFmt != g_mvFormat);
        const bool activeResChanged = g_tsr.renderW != 0 &&
            (g_tsr.renderW != renderW || g_tsr.renderH != renderH);
        bool reset = g_tsrReset || descChanged;
        if (descChanged)
        {
            LONG n = InterlockedIncrement(&g_tsrResChangeLogCount);
            if (g_cfg.logLevel >= 2 || (g_cfg.logLevel >= 1 && n <= 10))
                Log("[tsr] input descriptors/format changed (scene %ux%u -> %ux%u, depth %ux%u -> %ux%u, mv %ux%u -> %ux%u) resetting history",
                    g_tsr.lastSceneDescW, g_tsr.lastSceneDescH, sceneDesc.Width, sceneDesc.Height,
                    g_tsr.lastDepthW, g_tsr.lastDepthH, g_depthW, g_depthH,
                    g_tsr.lastMvW, g_tsr.lastMvH, g_mvW, g_mvH);
        }
        else if (activeResChanged)
        {
            LONG n = InterlockedIncrement(&g_tsrResChangeLogCount);
            if (g_cfg.logLevel >= 2 || (g_cfg.logLevel >= 1 && n <= 20))
                Log("[tsr] active render resolution %ux%u -> %ux%u (history preserved)",
                    g_tsr.renderW, g_tsr.renderH, renderW, renderH);
        }

        if (!RunTsr(ctx, srvs[0], g_depthSrv, mvSrvToBind,
                renderW, renderH, outDesc.Width, outDesc.Height, reset))
        {
            InterlockedIncrement(&g_tsrFails);
            markResetOnSkip = true;
            goto cleanup;
        }

        if (reset)
        {
            g_tsrReset = false;
            InterlockedIncrement(&g_tsrResetCount);
        }
        g_tsr.renderW = renderW;
        g_tsr.renderH = renderH;
        g_tsr.lastSceneDescW = sceneDesc.Width;
        g_tsr.lastSceneDescH = sceneDesc.Height;
        g_tsr.lastDepthW = g_depthW;
        g_tsr.lastDepthH = g_depthH;
        g_tsr.lastMvW = g_mvW;
        g_tsr.lastMvH = g_mvH;
        g_tsr.lastSceneFmt = sceneView.Format;
        g_tsr.lastDepthFmt = g_depthFormat;
        g_tsr.lastMvFmt = g_mvFormat;

        g_compositeValidatedThisFrame = true;
        ov.originalSrv0 = srvs[0];
        if (ov.originalSrv0) ov.originalSrv0->AddRef();
        ov.active = true;
        g_swapchainUpscaledThisFrame = true;
        ctx->PSSetShaderResources(0, 1, &g_tsr.histSrv[g_tsr.histRead]);

        if (g_cfg.logLevel >= 2 || (g_cfg.logLevel == 1 && reset))
        {
            Log("[tsr] dispatch %s sceneFmt=%d f=%ld %ux%u -> %ux%u (dispatches=%ld fails=%ld resets=%ld reset=%d texScale=(%.3f,%.3f) sceneDesc=%ux%u depth=%ux%u mv=%ux%u)",
                hdrShader ? "HDR" : "SDR", (int)sceneView.Format, g_frame, renderW, renderH, outDesc.Width, outDesc.Height,
                g_tsrDispatches, g_tsrFails, g_tsrResetCount, reset ? 1 : 0,
                texScaleU, texScaleV, sceneDesc.Width, sceneDesc.Height, g_depthW, g_depthH, g_mvW, g_mvH);
        }
        result = true;
    }

cleanup:
    if (psCb0) psCb0->Release();
    if (!result && markResetOnSkip)
    {
        g_tsrReset = true;
        if (ov.cbOverridden)
        {
            ctx->PSSetConstantBuffers(0, 1, &ov.originalCb0);
            ReleaseComPtr(ov.originalCb0);
            ov.cbOverridden = false;
        }
    }
    for (auto* s : srvs) if (s) s->Release();
    if (sceneRes) sceneRes->Release();
    if (uiRes) uiRes->Release();
    if (outRes) outRes->Release();
    if (rtv) rtv->Release();
    return result;
}

static void RestoreSwapchainOverride(ID3D11DeviceContext* ctx, SwapchainOverride& ov)
{
    if (ov.cbOverridden)
    {
        ctx->PSSetConstantBuffers(0, 1, &ov.originalCb0);
        ov.cbOverridden = false;
    }
    if (ov.originalCb0)
    {
        ov.originalCb0->Release();
        ov.originalCb0 = nullptr;
    }
    if (!ov.active) return;
    if (ov.originalSrv0)
    {
        ctx->PSSetShaderResources(0, 1, &ov.originalSrv0);
        ov.originalSrv0->Release();
        ov.originalSrv0 = nullptr;
    }
    else
    {
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->PSSetShaderResources(0, 1, &nullSrv);
    }
    ov.active = false;
}

// ---------------------------------------------------------------------------
// Hook implementations
// ---------------------------------------------------------------------------
static void VerboseDrawLog(uint32_t ps, int kind)
{
    if (g_cfg.logLevel >= 1 && InterlockedIncrement(&g_drawHookLogCount) <= 8)
        Log("[hook] Draw kind=%d ps=0x%08X", kind, ps);
    if (g_cfg.logLevel >= 2 && g_frame < 3 && ps && InterlockedIncrement(&g_drawLogCount) <= 500)
        Log("[draw] f=%ld kind=%d ps=0x%08X", g_frame, kind, ps);
}

static HRESULT STDMETHODCALLTYPE hk_CreatePixelShader(ID3D11Device* self, const void* bytecode, SIZE_T len, ID3D11ClassLinkage* linkage, ID3D11PixelShader** out)
{
    if (g_cfg.logLevel >= 1 && InterlockedIncrement(&g_psHookCount) <= 5)
        Log("[hook] CreatePixelShader len=%zu linkage=%p out=%p", (size_t)len, linkage, out);
    HRESULT hr = o_CreatePixelShader(self, bytecode, len, linkage, out);
    if (FAILED(hr))
    {
        static bool loggedFail = false;
        LogOnce(loggedFail, "[shader] CreatePixelShader FAILED hr=0x%08X len=%zu", (unsigned)hr, (size_t)len);
    }
    if (SUCCEEDED(hr) && out && *out && bytecode && len)
    {
        uint32_t h = Crc32(bytecode, len);
        AcquireSRWLockExclusive(&g_shaderLock);
        g_psHashes[(void*)*out] = h;
        ReleaseSRWLockExclusive(&g_shaderLock);
        if (h == kHashTaa || h == kHashTaaNoVel || h == kHashSwapchainA || h == kHashSwapchainB || h == kHashTonemapA || h == kHashTonemapB)
            Log("[shader] PS 0x%08X seen (len=%zu)", h, (size_t)len);
        else if (g_cfg.logLevel >= 1 && InterlockedIncrement(&g_psCreateLogCount) <= 8)
            Log("[shader] PS 0x%08X len=%zu", h, (size_t)len);
        else if (g_cfg.logLevel >= 2 && InterlockedIncrement(&g_psCreateLogCount) <= 800)
            Log("[shader] PS 0x%08X len=%zu", h, (size_t)len);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_CreateComputeShader(ID3D11Device* self, const void* bytecode, SIZE_T len, ID3D11ClassLinkage* linkage, ID3D11ComputeShader** out)
{
    if (g_cfg.logLevel >= 1 && InterlockedIncrement(&g_csHookCount) <= 5)
        Log("[hook] CreateComputeShader len=%zu linkage=%p out=%p", (size_t)len, linkage, out);
    HRESULT hr = o_CreateComputeShader(self, bytecode, len, linkage, out);
    if (FAILED(hr))
    {
        static bool loggedFail = false;
        LogOnce(loggedFail, "[shader] CreateComputeShader FAILED hr=0x%08X len=%zu", (unsigned)hr, (size_t)len);
    }
    if (SUCCEEDED(hr) && out && *out && bytecode && len)
    {
        uint32_t h = Crc32(bytecode, len);
        AcquireSRWLockExclusive(&g_shaderLock);
        g_csHashes[(void*)*out] = h;
        ReleaseSRWLockExclusive(&g_shaderLock);
        if (h == kHashDepthMvCS)
            Log("[shader] CS depth/MV 0x%08X seen (len=%zu)", h, (size_t)len);
        else if (g_cfg.logLevel >= 1 && InterlockedIncrement(&g_csCreateLogCount) <= 8)
            Log("[shader] CS 0x%08X len=%zu", h, (size_t)len);
        else if (g_cfg.logLevel >= 2 && InterlockedIncrement(&g_csCreateLogCount) <= 800)
            Log("[shader] CS 0x%08X len=%zu", h, (size_t)len);
    }
    return hr;
}

static void STDMETHODCALLTYPE hk_PSSetShader(ID3D11DeviceContext* self, ID3D11PixelShader* ps, ID3D11ClassInstance* const* ci, UINT n)
{
    tl_psHash = 0;
    if (ps)
    {
        AcquireSRWLockShared(&g_shaderLock);
        auto it = g_psHashes.find((void*)ps);
        if (it != g_psHashes.end()) tl_psHash = it->second;
        ReleaseSRWLockShared(&g_shaderLock);
    }
    o_PSSetShader(self, ps, ci, n);
}

static void STDMETHODCALLTYPE hk_CSSetShader(ID3D11DeviceContext* self, ID3D11ComputeShader* cs, ID3D11ClassInstance* const* ci, UINT n)
{
    tl_csHash = 0;
    if (cs)
    {
        AcquireSRWLockShared(&g_shaderLock);
        auto it = g_csHashes.find((void*)cs);
        if (it != g_csHashes.end()) tl_csHash = it->second;
        ReleaseSRWLockShared(&g_shaderLock);
    }
    o_CSSetShader(self, cs, ci, n);
}

static void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext* self, UINT vc, UINT start)
{
    uint32_t ps = tl_psHash;
    VerboseDrawLog(ps, 0);
    if (ps == kHashTaa || ps == kHashTaaNoVel)
    {
        if (HandleTaaDraw(self, ps)) return;
    }
    else if (ps == kHashSwapchainA || ps == kHashSwapchainB)
    {
        SwapchainOverride ov;
        HandleSwapchainDraw(self, ps, 0, ov);
        o_Draw(self, vc, start);
        RestoreSwapchainOverride(self, ov);
        return;
    }
    o_Draw(self, vc, start);
}

static void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext* self, UINT ic, UINT start, INT base)
{
    uint32_t ps = tl_psHash;
    VerboseDrawLog(ps, 1);
    if (ps == kHashTaa || ps == kHashTaaNoVel)
    {
        if (HandleTaaDraw(self, ps)) return;
    }
    else if (ps == kHashSwapchainA || ps == kHashSwapchainB)
    {
        SwapchainOverride ov;
        HandleSwapchainDraw(self, ps, 1, ov);
        o_DrawIndexed(self, ic, start, base);
        RestoreSwapchainOverride(self, ov);
        return;
    }
    o_DrawIndexed(self, ic, start, base);
}

static void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext* self, UINT vc, UINT inst, UINT startV, UINT startI)
{
    uint32_t ps = tl_psHash;
    VerboseDrawLog(ps, 2);
    if (ps == kHashTaa || ps == kHashTaaNoVel)
    {
        if (HandleTaaDraw(self, ps)) return;
    }
    else if (ps == kHashSwapchainA || ps == kHashSwapchainB)
    {
        SwapchainOverride ov;
        HandleSwapchainDraw(self, ps, 2, ov);
        o_DrawInstanced(self, vc, inst, startV, startI);
        RestoreSwapchainOverride(self, ov);
        return;
    }
    o_DrawInstanced(self, vc, inst, startV, startI);
}

static void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext* self, UINT ic, UINT inst, UINT startI, INT baseV, UINT startInst)
{
    uint32_t ps = tl_psHash;
    VerboseDrawLog(ps, 3);
    if (ps == kHashTaa || ps == kHashTaaNoVel)
    {
        if (HandleTaaDraw(self, ps)) return;
    }
    else if (ps == kHashSwapchainA || ps == kHashSwapchainB)
    {
        SwapchainOverride ov;
        HandleSwapchainDraw(self, ps, 3, ov);
        o_DrawIndexedInstanced(self, ic, inst, startI, baseV, startInst);
        RestoreSwapchainOverride(self, ov);
        return;
    }
    o_DrawIndexedInstanced(self, ic, inst, startI, baseV, startInst);
}

static void STDMETHODCALLTYPE hk_Dispatch(ID3D11DeviceContext* self, UINT x, UINT y, UINT z)
{
    if (g_cfg.enable && self == g_context && tl_csHash == kHashDepthMvCS)
    {
        g_depthValidThisFrame = false;
        InterlockedIncrement(&g_depthDispatches);
        ID3D11ShaderResourceView* srv = nullptr;
        self->CSGetShaderResources(1, 1, &srv);
        if (srv)
        {
            ID3D11Resource* res = nullptr;
            srv->GetResource(&res);
            D3D11_TEXTURE2D_DESC desc{};
            if (res)
            {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                srv->GetDesc(&sd);
                if (GetTextureDescFromResource(res, &desc) && IsSingleSample2D(desc) &&
                    sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && IsSupportedDepthFormat(sd.Format))
                {
                    if (g_depthSrv) g_depthSrv->Release();
                    g_depthSrv = srv; // transfer reference
                    srv = nullptr;
                    g_depthFormat = sd.Format;
                    g_depthW = desc.Width;
                    g_depthH = desc.Height;
                    g_depthValidThisFrame = true;
                    if (g_cfg.logLevel >= 2)
                        Log("[depth] captured %ux%u %s viewFmt=%d", desc.Width, desc.Height, FormatName(sd.Format), (int)sd.Format);
                }
                else
                {
                    g_depthValidThisFrame = false;
                    static bool loggedDepth = false;
                    LogOnce(loggedDepth, "[tsr] unsupported depth texture %ux%u viewFmt=%d viewDim=%d samples=%u",
                        desc.Width, desc.Height, (int)sd.Format, (int)sd.ViewDimension, desc.SampleDesc.Count);
                }
                res->Release();
            }
            if (srv) srv->Release();
        }
    }
    o_Dispatch(self, x, y, z);
}

static void STDMETHODCALLTYPE hk_UpdateSubresource(ID3D11DeviceContext* self, ID3D11Resource* res, UINT sub, const D3D11_BOX* box, const void* data, UINT rowPitch, UINT depthPitch)
{
    if (data && box == nullptr)
        RecordCbShadow(res, data);
    o_UpdateSubresource(self, res, sub, box, data, rowPitch, depthPitch);
}

static HRESULT STDMETHODCALLTYPE hk_Map(ID3D11DeviceContext* self, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* mapped)
{
    HRESULT hr = o_Map(self, res, sub, type, flags, mapped);
    if (SUCCEEDED(hr) && mapped && GetCbDesc(res, nullptr))
    {
        AcquireSRWLockExclusive(&g_cbLock);
        g_mappedCbs[res] = mapped->pData;
        ReleaseSRWLockExclusive(&g_cbLock);
    }
    return hr;
}

static void STDMETHODCALLTYPE hk_Unmap(ID3D11DeviceContext* self, ID3D11Resource* res, UINT sub)
{
    void* data = nullptr;
    AcquireSRWLockExclusive(&g_cbLock);
    auto it = g_mappedCbs.find(res);
    if (it != g_mappedCbs.end()) { data = it->second; g_mappedCbs.erase(it); }
    ReleaseSRWLockExclusive(&g_cbLock);
    if (data && GetCbDesc(res, nullptr))
        RecordCbShadow(res, data);
    o_Unmap(self, res, sub);
}

// ---------------------------------------------------------------------------
// DXGI / swapchain hooks
// ---------------------------------------------------------------------------
static const GUID IID_IDXGIFactory2_C = { 0x50c83a1c, 0xe072, 0x4c48, { 0x87,0xb0,0x36,0x30,0xfa,0x36,0xa6,0xd0 } };
static const GUID IID_IDXGIFactory1_C = { 0x770aae78, 0xf26f, 0x4dba, { 0xa8,0x29,0x25,0x3c,0x83,0xd1,0xb3,0x87 } };

static HRESULT (STDMETHODCALLTYPE* o_Present)(IDXGISwapChain*, UINT, UINT) = nullptr;
static HRESULT (STDMETHODCALLTYPE* o_ResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT) = nullptr;

// ---------------------------------------------------------------------------
// Runtime toggle: gamepad-first (SteamOS handheld), F10 keyboard fallback.
// Only flips g_cfg.enable for this session; the INI file is never modified.
// ---------------------------------------------------------------------------
struct TsrXInputGamepad
{
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct TsrXInputState
{
    DWORD dwPacketNumber;
    TsrXInputGamepad Gamepad;
};

struct TsrXInputVibration
{
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
};

typedef DWORD (WINAPI* PFN_XInputGetState)(DWORD, TsrXInputState*);
typedef DWORD (WINAPI* PFN_XInputSetState)(DWORD, TsrXInputVibration*);

struct TsrXInputApi
{
    HMODULE module = nullptr;
    PFN_XInputGetState getState = nullptr;
    PFN_XInputSetState setState = nullptr;
    const char* name = "";
};

static TsrXInputApi g_xinputApis[3];
static int g_xinputApiCount = 0;
static bool g_xinputInit = false;
static tsr_toggle::ToggleGesture g_toggleGesture;
static const ULONGLONG kToggleHoldMs = (ULONGLONG)tsr_toggle::kHoldMs;
static int g_rumbleApi = -1;
static int g_rumbleSlot = -1;
static ULONGLONG g_rumbleEnd = 0;

static void EnsureXInput()
{
    if (g_xinputInit) return;
    g_xinputInit = true;
    const char* candidates[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
    for (const char* dll : candidates)
    {
        if (g_xinputApiCount >= 3) break;
        HMODULE m = LoadLibraryA(dll);
        if (!m) continue;
        auto getState = (PFN_XInputGetState)GetProcAddress(m, "XInputGetState");
        if (!getState)
        {
            FreeLibrary(m);
            continue;
        }
        auto setState = (PFN_XInputSetState)GetProcAddress(m, "XInputSetState");
        TsrXInputApi& api = g_xinputApis[g_xinputApiCount++];
        api.module = m;
        api.getState = getState;
        api.setState = setState;
        api.name = dll;
    }
    if (g_xinputApiCount > 0)
    {
        char loaded[96] = {};
        size_t pos = 0;
        for (int i = 0; i < g_xinputApiCount; i++)
        {
            int n = snprintf(loaded + pos, sizeof(loaded) - pos, "%s%s",
                i ? ", " : "", g_xinputApis[i].name);
            if (n <= 0) break;
            pos += (size_t)n;
            if (pos >= sizeof(loaded)) break;
        }
        Log("[toggle] XInput ready (%s); hold L3+R3 for %llu ms (F10 fallback)",
            loaded, (unsigned long long)kToggleHoldMs);
    }
    else
    {
        Log("[toggle] XInput unavailable; gamepad combo disabled (F10 fallback active)");
    }
}

static void StopRumbleIfNeeded()
{
    if (g_rumbleApi < 0 || g_rumbleApi >= g_xinputApiCount) return;
    if (GetTickCount64() < g_rumbleEnd) return;
    TsrXInputApi& api = g_xinputApis[g_rumbleApi];
    if (api.setState)
    {
        TsrXInputVibration off{ 0, 0 };
        api.setState((DWORD)g_rumbleSlot, &off);
    }
    g_rumbleApi = -1;
    g_rumbleSlot = -1;
}

static int g_confirmApi = -1, g_confirmSlot = -1;

static void ConfirmMode(int apiIndex, int slot, bool tsr)
{
    if (apiIndex >= 0 && apiIndex < g_xinputApiCount && g_xinputApis[apiIndex].setState)
    {
        TsrXInputVibration buzz{ 0xB000, 0xB000 };
        if (g_xinputApis[apiIndex].setState((DWORD)slot, &buzz) == 0)
        {
            g_rumbleApi = apiIndex;
            g_rumbleSlot = slot;
            g_rumbleEnd = GetTickCount64() + (tsr ? 350 : 100);
        }
    }
}

static void ToggleModRuntime(int apiIndex, int slot)
{
    g_cfg.enable = !g_cfg.enable;
    g_loggedNativeTaa = false;
    g_tsrReset = true;
    g_compositeReady = false;
    g_jitterPhase.Reset();

    // Do not indicate TSR success merely because the user requested it.
    g_confirmApi = g_cfg.enable ? apiIndex : -1;
    g_confirmSlot = slot;
    if (!g_cfg.enable) ConfirmMode(apiIndex, slot, false);

    Log("[toggle] -> %s (%s); INI unchanged",
        g_cfg.enable ? "TSR ENABLED" : "TSR DISABLED / built-in TAA",
        g_cfg.enable ? "waiting for valid scene inputs" : "native resolve and composite unchanged");
}

static void PollRuntimeToggle(ULONGLONG now)
{
    EnsureXInput();
    StopRumbleIfNeeded();

    // Keyboard fallback for desktop testing.
    const bool kbDown = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;

    tsr_toggle::PadSample pads[tsr_toggle::kPadSlots];
    static bool loggedConnected = false;
    static bool loggedStart = false;
    for (int a = 0; a < g_xinputApiCount; a++)
    {
        TsrXInputApi& api = g_xinputApis[a];
        for (int slot = 0; slot < tsr_toggle::kPadSlots; slot++)
        {
            TsrXInputState st{};
            if (api.getState((DWORD)slot, &st) != 0) continue;
            pads[slot].Observe(a, st.Gamepad.wButtons);
            LogOnce(loggedConnected, "[toggle] gamepad connected: %s slot %d", api.name, slot);
            // Diagnose Steam Input routing without remapping or consuming Start.
            if (st.Gamepad.wButtons & 0x0010)
                LogOnce(loggedStart, "[input] Start reached XInput: %s slot %d", api.name, slot);
        }
    }

    const auto action = g_toggleGesture.Update(now, kbDown, pads);
    if (action.toggle)
        ToggleModRuntime(action.padApi, action.padSlot);
}

static void ResetPerFrameCapture()
{
    g_depthValidThisFrame = false;
    g_taaSeenThisFrame = false;
    g_mvValidThisFrame = false;
    g_noVelThisFrame = false;
    g_jitterValidThisFrame = false;
    g_taaBypassedThisFrame = false;
    g_idsCapturedThisFrame = false;
    g_swapchainUpscaledThisFrame = false;
    g_compositeValidatedThisFrame = false;
    ReleaseComPtr(g_mvSrv);
    ReleaseComPtr(g_depthSrv);
}

static HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain* self, UINT sync, UINT flags)
{
    if (flags & DXGI_PRESENT_TEST) return o_Present(self, sync, flags);
    LONG f = InterlockedIncrement(&g_frame) - 1;

    if (g_cfg.logLevel >= 1 && InterlockedIncrement(&g_presentLogCount) <= 3)
        Log("[present] f=%ld swap=%p upscaled=%d", f, self, g_swapchainUpscaledThisFrame);

    if (g_cfg.logLevel >= 1 && (f - g_lastStatsFrame) >= 600)
    {
        g_lastStatsFrame = f;
        Log("[stats] f=%ld taa=%ld noVel=%ld depthCS=%ld swapDraws=%ld tsr=%ld fails=%ld noData=%ld resets=%ld res=%ux%u->%ux%u jitter=(%.3f,%.3f)",
            f, g_taaDraws, g_taaNoVelDraws, g_depthDispatches, g_swapchainDraws, g_tsrDispatches, g_tsrFails,
            g_skipNoData, g_tsrResetCount, g_tsr.renderW, g_tsr.renderH, g_tsr.outW, g_tsr.outH,
            g_jitterX, g_jitterY);
    }
    if (g_cfg.logLevel >= 2 && f < 5)
    {
        Log("[present] f=%ld swap=%p taa=%d depth=%d mv=%d jitter=%d upscaled=%d",
            f, self, g_taaSeenThisFrame, g_depthValidThisFrame, g_mvValidThisFrame, g_jitterValidThisFrame,
            g_swapchainUpscaledThisFrame);
    }

    if (!g_swapchainUpscaledThisFrame)
        g_tsrReset = true;
    HRESULT hr = o_Present(self, sync, flags);
    g_compositeReady = g_compositeValidatedThisFrame && hr == S_OK;
    if (!g_compositeReady)
    {
        g_tsrReset = true;
        g_jitterPhase.Reset();
    }
    if (g_confirmApi >= 0 && g_swapchainUpscaledThisFrame && hr == S_OK)
    {
        ConfirmMode(g_confirmApi, g_confirmSlot, true);
        g_confirmApi = -1;
    }
    ResetPerFrameCapture();
    PollRuntimeToggle(GetTickCount64());
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_ResizeBuffers(IDXGISwapChain* self, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    Log("[swap] ResizeBuffers %ux%u fmt=%s(%d) flags=0x%X", w, h, FormatName(fmt), (int)fmt, flags);
    g_tsrReset = true;
    g_compositeReady = false;
    g_jitterPhase.Reset();
    ResetPerFrameCapture();
    HRESULT hr = o_ResizeBuffers(self, count, w, h, fmt, flags);
    if (SUCCEEDED(hr))
    {
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(self->GetDesc(&d)))
        {
            g_swapOutW = d.BufferDesc.Width;
            g_swapOutH = d.BufferDesc.Height;
        }
    }
    return hr;
}

static void PatchSwapChain(IDXGISwapChain* sc)
{
    if (!sc) return;
    PatchVtableSlot(sc, 8, (void*)hk_Present, (void**)&o_Present);
    PatchVtableSlot(sc, 13, (void*)hk_ResizeBuffers, (void**)&o_ResizeBuffers);
    DXGI_SWAP_CHAIN_DESC d{};
    if (SUCCEEDED(sc->GetDesc(&d)))
    {
        g_swapOutW = d.BufferDesc.Width;
        g_swapOutH = d.BufferDesc.Height;
        Log("[swap] created %ux%u fmt=%s(%d) samples=%u windowed=%d hwnd=%p",
            d.BufferDesc.Width, d.BufferDesc.Height, FormatName(d.BufferDesc.Format), (int)d.BufferDesc.Format,
            d.SampleDesc.Count, d.Windowed, d.OutputWindow);
    }
}

static HRESULT (STDMETHODCALLTYPE* o_CreateSwapChain)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**) = nullptr;
static HRESULT (STDMETHODCALLTYPE* o_CreateSwapChainForHwnd)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**) = nullptr;
static HRESULT (STDMETHODCALLTYPE* o_CreateSwapChainForComposition)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**) = nullptr;

static HRESULT STDMETHODCALLTYPE hk_CreateSwapChain(IDXGIFactory* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** sc)
{
    HRESULT hr = o_CreateSwapChain(self, dev, desc, sc);
    Log("[swap] CreateSwapChain hr=0x%08X %ux%u fmt=%s(%d)", (unsigned)hr,
        desc ? desc->BufferDesc.Width : 0, desc ? desc->BufferDesc.Height : 0,
        desc ? FormatName(desc->BufferDesc.Format) : "?", desc ? (int)desc->BufferDesc.Format : 0);
    if (SUCCEEDED(hr) && sc && *sc) PatchSwapChain(*sc);
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_CreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* dev, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* out, IDXGISwapChain1** sc)
{
    HRESULT hr = o_CreateSwapChainForHwnd(self, dev, hwnd, desc, fs, out, sc);
    Log("[swap] CreateSwapChainForHwnd hr=0x%08X %ux%u fmt=%s(%d) swapEffect=%d", (unsigned)hr,
        desc ? desc->Width : 0, desc ? desc->Height : 0, desc ? FormatName(desc->Format) : "?",
        desc ? (int)desc->Format : 0, desc ? (int)desc->SwapEffect : -1);
    if (SUCCEEDED(hr) && sc && *sc) PatchSwapChain((IDXGISwapChain*)*sc);
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_CreateSwapChainForComposition(IDXGIFactory2* self, IUnknown* dev, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* out, IDXGISwapChain1** sc)
{
    HRESULT hr = o_CreateSwapChainForComposition(self, dev, desc, fs, out, sc);
    Log("[swap] CreateSwapChainForComposition hr=0x%08X", (unsigned)hr);
    if (SUCCEEDED(hr) && sc && *sc) PatchSwapChain((IDXGISwapChain*)*sc);
    return hr;
}

static void PatchFactory(void* factory)
{
    if (!factory) return;
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(((IUnknown*)factory)->QueryInterface(IID_IDXGIFactory2_C, (void**)&f2)) && f2)
    {
        PatchVtableSlot(f2, 10, (void*)hk_CreateSwapChain, (void**)&o_CreateSwapChain);
        PatchVtableSlot(f2, 15, (void*)hk_CreateSwapChainForHwnd, (void**)&o_CreateSwapChainForHwnd);
        PatchVtableSlot(f2, 24, (void*)hk_CreateSwapChainForComposition, (void**)&o_CreateSwapChainForComposition);
        Log("[dxgi] factory2 patched %p vtbl=%p", f2, *(void***)f2);
        f2->Release();
    }
    else
    {
        IDXGIFactory1* f1 = nullptr;
        if (SUCCEEDED(((IUnknown*)factory)->QueryInterface(IID_IDXGIFactory1_C, (void**)&f1)) && f1)
        {
            PatchVtableSlot(f1, 10, (void*)hk_CreateSwapChain, (void**)&o_CreateSwapChain);
            Log("[dxgi] factory1 patched %p vtbl=%p", f1, *(void***)f1);
            f1->Release();
        }
    }
}

static HRESULT (WINAPI* o_CreateDXGIFactory)(REFIID, void**) = nullptr;
static HRESULT (WINAPI* o_CreateDXGIFactory1)(REFIID, void**) = nullptr;
static HRESULT (WINAPI* o_CreateDXGIFactory2)(UINT, REFIID, void**) = nullptr;

static HRESULT WINAPI hk_CreateDXGIFactory(REFIID riid, void** ppFactory)
{
    HRESULT hr = o_CreateDXGIFactory(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactory(*ppFactory);
    return hr;
}
static HRESULT WINAPI hk_CreateDXGIFactory1(REFIID riid, void** ppFactory)
{
    HRESULT hr = o_CreateDXGIFactory1(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactory(*ppFactory);
    return hr;
}
static HRESULT WINAPI hk_CreateDXGIFactory2(UINT flags, REFIID riid, void** ppFactory)
{
    HRESULT hr = o_CreateDXGIFactory2(flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) PatchFactory(*ppFactory);
    return hr;
}

// ---------------------------------------------------------------------------
// D3D11 device creation hooks
// ---------------------------------------------------------------------------
typedef HRESULT (WINAPI* PFN_D3D11CreateDevice)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
static PFN_D3D11CreateDevice g_realD3D11CreateDevice = nullptr;

typedef HRESULT (WINAPI* PFN_D3D11CreateDeviceAndSwapChain)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**,
    D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
static PFN_D3D11CreateDeviceAndSwapChain g_realD3D11CreateDeviceAndSwapChain = nullptr;

static const GUID IID_Device1_C = { 0xa04bfb29, 0x08ef, 0x43d6, { 0xa4,0x9c,0xa9,0xbd,0xbd,0xcb,0xe6,0x86 } };
static const GUID IID_Device2_C = { 0x9d06dffa, 0xd1e5, 0x4d07, { 0x83,0xa8,0x1b,0xb1,0x23,0xf2,0xf8,0x41 } };
static const GUID IID_Device3_C = { 0xa05c8c37, 0xd2c6, 0x4732, { 0xb3,0xa0,0x9c,0xe0,0xb0,0xdc,0x9a,0xe6 } };
static const GUID IID_Device4_C = { 0x8992ab71, 0x02e6, 0x4b8d, { 0xba,0x48,0xb0,0x56,0xdc,0xda,0x42,0xc4 } };
static const GUID IID_Context1_C = { 0xbb2c6faa, 0xb5fb, 0x4082, { 0x8e,0x6b,0x38,0x8b,0x8c,0xfa,0x90,0xe1 } };
static const GUID IID_Context2_C = { 0x420d5b32, 0xb90c, 0x4da4, { 0xbe,0xf0,0x35,0x9f,0x6a,0x24,0xa8,0x3a } };
static const GUID IID_Context3_C = { 0xb4e3c01d, 0xe79e, 0x4637, { 0x91,0xb2,0x51,0x0e,0x9f,0x4c,0x9b,0x8f } };

static void HookContextVtable(void* ctx)
{
    if (!ctx) return;
    PatchVtableSlot(ctx, 9, (void*)hk_PSSetShader, (void**)&o_PSSetShader);
    PatchVtableSlot(ctx, 69, (void*)hk_CSSetShader, (void**)&o_CSSetShader);
    PatchVtableSlot(ctx, 12, (void*)hk_DrawIndexed, (void**)&o_DrawIndexed);
    PatchVtableSlot(ctx, 13, (void*)hk_Draw, (void**)&o_Draw);
    PatchVtableSlot(ctx, 20, (void*)hk_DrawIndexedInstanced, (void**)&o_DrawIndexedInstanced);
    PatchVtableSlot(ctx, 21, (void*)hk_DrawInstanced, (void**)&o_DrawInstanced);
    PatchVtableSlot(ctx, 41, (void*)hk_Dispatch, (void**)&o_Dispatch);
    PatchVtableSlot(ctx, 48, (void*)hk_UpdateSubresource, (void**)&o_UpdateSubresource);
    PatchVtableSlot(ctx, 14, (void*)hk_Map, (void**)&o_Map);
    PatchVtableSlot(ctx, 15, (void*)hk_Unmap, (void**)&o_Unmap);
}

static void HookDeviceVtable(void* dev)
{
    if (!dev) return;
    PatchVtableSlot(dev, 15, (void*)hk_CreatePixelShader, (void**)&o_CreatePixelShader);
    PatchVtableSlot(dev, 18, (void*)hk_CreateComputeShader, (void**)&o_CreateComputeShader);
}

static void ReleaseDeviceState()
{
    ReleaseTsrAll();
    ResetPerFrameCapture();
    g_compositeReady = false;
    g_jitterPhase.Reset();
    g_tsrReset = true;
}

static void InstallHooks(ID3D11Device* device)
{
    if (!device) return;
    if (g_device != device)
    {
        ReleaseDeviceState();
        if (g_context) { g_context->Release(); g_context = nullptr; }
        if (g_device) { g_device->Release(); g_device = nullptr; }
        g_device = device;
        g_device->AddRef();
        g_tsrReset = true;
    }

    HookDeviceVtable(device);
    const GUID* devIids[] = { &IID_Device1_C, &IID_Device2_C, &IID_Device3_C, &IID_Device4_C };
    for (auto* iid : devIids)
    {
        void* p = nullptr;
        if (SUCCEEDED(device->QueryInterface(*iid, &p)) && p)
        {
            HookDeviceVtable(p);
            ((IUnknown*)p)->Release();
        }
    }

    ID3D11DeviceContext* ctx = nullptr;
    device->GetImmediateContext(&ctx);
    if (ctx)
    {
        if (!g_context)
        {
            g_context = ctx;
            g_context->AddRef();
        }
        HookContextVtable(ctx);
        const GUID* ctxIids[] = { &IID_Context1_C, &IID_Context2_C, &IID_Context3_C };
        for (auto* iid : ctxIids)
        {
            void* p = nullptr;
            if (SUCCEEDED(ctx->QueryInterface(*iid, &p)) && p)
            {
                HookContextVtable(p);
                ((IUnknown*)p)->Release();
            }
        }
        ctx->Release();
    }

    Log("[d3d11] hooks installed device=%p featureLevel=0x%X ctx=%p", device, (unsigned)device->GetFeatureLevel(), g_context);
    g_hooksInstalled = true;
}

static HRESULT WINAPI hk_D3D11CreateDevice(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels, UINT numFeatureLevels, UINT sdkVersion, ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext)
{
    if (!g_realD3D11CreateDevice)
    {
        HMODULE d3d11 = LoadLibraryA("d3d11.dll");
        if (d3d11)
            g_realD3D11CreateDevice = (PFN_D3D11CreateDevice)GetProcAddress(d3d11, "D3D11CreateDevice");
    }
    if (!g_realD3D11CreateDevice)
    {
        Log("[d3d11] failed to resolve D3D11CreateDevice");
        return E_FAIL;
    }
    HRESULT hr = g_realD3D11CreateDevice(adapter, driverType, software, flags, featureLevels, numFeatureLevels, sdkVersion, ppDevice, pFeatureLevel, ppImmediateContext);
    Log("[d3d11] D3D11CreateDevice -> hr=0x%08X device=%p fl=0x%X", (unsigned)hr, ppDevice ? *ppDevice : nullptr, pFeatureLevel ? (unsigned)*pFeatureLevel : 0);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice)
    {
        InstallHooks(*ppDevice);
        if (ppImmediateContext && *ppImmediateContext)
            HookContextVtable(*ppImmediateContext);
    }
    return hr;
}

static HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driverType, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* featureLevels, UINT numFeatureLevels, UINT sdkVersion, const DXGI_SWAP_CHAIN_DESC* swapDesc,
    IDXGISwapChain** ppSwapChain, ID3D11Device** ppDevice, D3D_FEATURE_LEVEL* pFeatureLevel, ID3D11DeviceContext** ppImmediateContext)
{
    if (!g_realD3D11CreateDeviceAndSwapChain)
    {
        HMODULE d3d11 = LoadLibraryA("d3d11.dll");
        if (d3d11)
            g_realD3D11CreateDeviceAndSwapChain = (PFN_D3D11CreateDeviceAndSwapChain)GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain");
    }
    if (!g_realD3D11CreateDeviceAndSwapChain)
    {
        Log("[d3d11] failed to resolve D3D11CreateDeviceAndSwapChain");
        return E_FAIL;
    }
    HRESULT hr = g_realD3D11CreateDeviceAndSwapChain(adapter, driverType, software, flags, featureLevels, numFeatureLevels, sdkVersion, swapDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
    Log("[d3d11] D3D11CreateDeviceAndSwapChain -> hr=0x%08X", (unsigned)hr);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) InstallHooks(*ppDevice);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) PatchSwapChain(*ppSwapChain);
    return hr;
}

// ---------------------------------------------------------------------------
// Dynamic load interception
// ---------------------------------------------------------------------------
static HMODULE GetRealWinHttp();

static FARPROC WINAPI hk_GetProcAddress(HMODULE mod, LPCSTR name)
{
    FARPROC p = o_GetProcAddress(mod, name);
    if (mod && mod == g_selfModule && name)
    {
        HMODULE real = GetRealWinHttp();
        if (real && real != mod)
        {
            FARPROC rp = o_GetProcAddress(real, name);
            if (!p && rp)
            {
                Log("[winhttp] Redirected %s to real winhttp %p", name, (void*)rp);
                p = rp;
            }
        }
    }
    if (!p || !name || HIWORD((uintptr_t)name) == 0) return p;

    if (strcmp(name, "D3D11CreateDevice") == 0)
    {
        if (!g_realD3D11CreateDevice) g_realD3D11CreateDevice = (PFN_D3D11CreateDevice)p;
        return (FARPROC)hk_D3D11CreateDevice;
    }
    if (strcmp(name, "D3D11CreateDeviceAndSwapChain") == 0)
    {
        if (!g_realD3D11CreateDeviceAndSwapChain) g_realD3D11CreateDeviceAndSwapChain = (PFN_D3D11CreateDeviceAndSwapChain)p;
        return (FARPROC)hk_D3D11CreateDeviceAndSwapChain;
    }
    if (strcmp(name, "CreateDXGIFactory") == 0)
    {
        o_CreateDXGIFactory = (decltype(o_CreateDXGIFactory))p;
        return (FARPROC)hk_CreateDXGIFactory;
    }
    if (strcmp(name, "CreateDXGIFactory1") == 0)
    {
        o_CreateDXGIFactory1 = (decltype(o_CreateDXGIFactory1))p;
        return (FARPROC)hk_CreateDXGIFactory1;
    }
    if (strcmp(name, "CreateDXGIFactory2") == 0)
    {
        o_CreateDXGIFactory2 = (decltype(o_CreateDXGIFactory2))p;
        return (FARPROC)hk_CreateDXGIFactory2;
    }
    return p;
}

static HMODULE WINAPI hk_LoadLibraryA(LPCSTR name)
{
    HMODULE h = o_LoadLibraryA(name);
    if (name && (_stricmp(name, "d3d11.dll") == 0 || _stricmp(name, "dxgi.dll") == 0))
        Log("[loadlib] LoadLibraryA(%s) -> %p", name, h);
    return h;
}

static HMODULE WINAPI hk_LoadLibraryW(LPCWSTR name)
{
    HMODULE h = o_LoadLibraryW(name);
    if (name && (wcsstr(name, L"d3d11") || wcsstr(name, L"dxgi")))
        Log("[loadlib] LoadLibraryW(%ls) -> %p", name, h);
    return h;
}

// ---------------------------------------------------------------------------
// WinHTTP forwarding (our DLL is named winhttp.dll)
// ---------------------------------------------------------------------------
static HMODULE GetRealWinHttp()
{
    static HMODULE real = nullptr;
    if (!real)
    {
        wchar_t sysDir[MAX_PATH] = {};
        if (GetSystemDirectoryW(sysDir, MAX_PATH))
        {
            wchar_t path[MAX_PATH * 2];
            swprintf(path, L"%s\\winhttp.dll", sysDir);
            real = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!real)
                real = LoadLibraryW(path);
        }
        if (!real)
            real = LoadLibraryW(L"C:\\windows\\system32\\winhttp.dll");
        if (real == g_selfModule)
        {
            Log("[winhttp] ERROR: real winhttp resolved to self %p", real);
            real = nullptr;
        }
        else
        {
            Log("[winhttp] real winhttp module=%p self=%p", real, g_selfModule);
        }
    }
    return real;
}

#define FW_WINHTTP(name, ret, args, callargs, failval) \
    extern "C" __declspec(dllexport) ret WINAPI name args \
    { \
        typedef ret (WINAPI* Fn) args; \
        static Fn fn = nullptr; \
        if (!fn) { HMODULE m = GetRealWinHttp(); if (m) fn = (Fn)GetProcAddress(m, #name); } \
        if (!fn) return failval; \
        return fn callargs; \
    }

FW_WINHTTP(WinHttpAddRequestHeaders,
    BOOL,
    (HINTERNET hRequest, LPCWSTR pwszHeaders, DWORD dwHeadersLength, DWORD dwModifiers),
    (hRequest, pwszHeaders, dwHeadersLength, dwModifiers), FALSE)

FW_WINHTTP(WinHttpOpen,
    HINTERNET,
    (LPCWSTR pszAgentW, DWORD dwAccessType, LPCWSTR pszProxyW, LPCWSTR pszProxyBypassW, DWORD dwFlags),
    (pszAgentW, dwAccessType, pszProxyW, pszProxyBypassW, dwFlags), nullptr)

FW_WINHTTP(WinHttpConnect,
    HINTERNET,
    (HINTERNET hSession, LPCWSTR pszServerName, INTERNET_PORT nServerPort, DWORD dwReserved),
    (hSession, pszServerName, nServerPort, dwReserved), nullptr)

FW_WINHTTP(WinHttpOpenRequest,
    HINTERNET,
    (HINTERNET hConnect, LPCWSTR pszVerb, LPCWSTR pszObjectName, LPCWSTR pszVersion,
     LPCWSTR pszReferrer, LPCWSTR* pplpszAcceptTypes, DWORD dwFlags),
    (hConnect, pszVerb, pszObjectName, pszVersion, pszReferrer, pplpszAcceptTypes, dwFlags), nullptr)

FW_WINHTTP(WinHttpSendRequest,
    BOOL,
    (HINTERNET hRequest, LPCWSTR lpszHeaders, DWORD dwHeadersLength, LPVOID lpOptional,
     DWORD dwOptionalLength, DWORD dwTotalLength, DWORD_PTR dwContext),
    (hRequest, lpszHeaders, dwHeadersLength, lpOptional, dwOptionalLength, dwTotalLength, dwContext), FALSE)

FW_WINHTTP(WinHttpReceiveResponse,
    BOOL,
    (HINTERNET hRequest, LPVOID lpReserved),
    (hRequest, lpReserved), FALSE)

FW_WINHTTP(WinHttpQueryDataAvailable,
    BOOL,
    (HINTERNET hRequest, LPDWORD lpdwNumberOfBytesAvailable),
    (hRequest, lpdwNumberOfBytesAvailable), FALSE)

FW_WINHTTP(WinHttpReadData,
    BOOL,
    (HINTERNET hRequest, LPVOID lpBuffer, DWORD dwNumberOfBytesToRead, LPDWORD lpdwNumberOfBytesRead),
    (hRequest, lpBuffer, dwNumberOfBytesToRead, lpdwNumberOfBytesRead), FALSE)

FW_WINHTTP(WinHttpWriteData,
    BOOL,
    (HINTERNET hRequest, LPCVOID lpBuffer, DWORD dwNumberOfBytesToWrite, LPDWORD lpdwNumberOfBytesWritten),
    (hRequest, lpBuffer, dwNumberOfBytesToWrite, lpdwNumberOfBytesWritten), FALSE)

FW_WINHTTP(WinHttpCloseHandle,
    BOOL,
    (HINTERNET hInternet),
    (hInternet), FALSE)

FW_WINHTTP(WinHttpSetOption,
    BOOL,
    (HINTERNET hInternet, DWORD dwOption, LPVOID lpBuffer, DWORD dwBufferLength),
    (hInternet, dwOption, lpBuffer, dwBufferLength), FALSE)

FW_WINHTTP(WinHttpQueryHeaders,
    BOOL,
    (HINTERNET hRequest, DWORD dwInfoLevel, LPCWSTR pwszName, LPVOID lpBuffer, LPDWORD lpdwBufferLength, LPDWORD lpdwIndex),
    (hRequest, dwInfoLevel, pwszName, lpBuffer, lpdwBufferLength, lpdwIndex), FALSE)

FW_WINHTTP(WinHttpQueryOption,
    BOOL,
    (HINTERNET hInternet, DWORD dwOption, LPVOID lpBuffer, LPDWORD lpdwBufferLength),
    (hInternet, dwOption, lpBuffer, lpdwBufferLength), FALSE)

FW_WINHTTP(WinHttpSetTimeouts,
    BOOL,
    (HINTERNET hInternet, int nResolveTimeout, int nConnectTimeout, int nSendTimeout, int nReceiveTimeout),
    (hInternet, nResolveTimeout, nConnectTimeout, nSendTimeout, nReceiveTimeout), FALSE)

// ---------------------------------------------------------------------------
// Entry
// ---------------------------------------------------------------------------
static void InitLog(int logLevel)
{
    if (logLevel <= 0)
        return;
    char path[MAX_PATH * 2];
    snprintf(path, sizeof(path), "%sShadowOfWar_TSR.log", g_exeDir);
    g_log = fopen(path, "w");
    if (g_log)
        Log("Shadow of War Temporal Super Resolution (self-contained) loaded");
}

static void InitModFromDllMain(HMODULE module)
{
    g_selfModule = module;
    InitPaths();

    std::string ini = FindIniPath();
    int logLevel = (int)GetPrivateProfileIntA("Diagnostics", "LogLevel", 1, ini.c_str());
    InitLog(logLevel);
    LoadConfig(ini);

    Log("[init] self=%p exeDir=%s", module, g_exeDir);
    HMODULE exe = GetModuleHandleA(nullptr);
    bool okGetProc = PatchIAT(exe, "GetProcAddress", (void*)hk_GetProcAddress, (void**)&o_GetProcAddress);
    bool okLoadA = PatchIAT(exe, "LoadLibraryA", (void*)hk_LoadLibraryA, (void**)&o_LoadLibraryA);
    bool okLoadW = PatchIAT(exe, "LoadLibraryW", (void*)hk_LoadLibraryW, (void**)&o_LoadLibraryW);
    bool okDelay = PatchDelayIAT(exe, "d3d11.dll", "D3D11CreateDevice", (void*)hk_D3D11CreateDevice, nullptr);
    Log("[init] GetProcAddress=%d LoadLibraryA=%d LoadLibraryW=%d delayD3D11=%d", okGetProc, okLoadA, okLoadW, okDelay);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hModule);
        InitModFromDllMain(hModule);
    }
    return TRUE;
}
