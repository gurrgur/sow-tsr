// Offscreen regression test. Use the actual hooks and runtime HLSL compiler;
// stand in for the game's Draw, Dispatch and Present, not the mod's dispatch.
#include "../src/dllmain.cpp"
#include <cstdlib>

#define CHECK(x) do { if (!(x)) { Log("FAIL line %d: %s", __LINE__, #x); std::exit(1); } } while (0)

constexpr UINT W = 32, H = 24;
struct Texture
{
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    Texture(DXGI_FORMAT format, UINT w = W, UINT h = H, bool target = false)
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w; desc.Height = h;
        desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (target ? D3D11_BIND_RENDER_TARGET : 0);
        CHECK(SUCCEEDED(g_device->CreateTexture2D(&desc, nullptr, &tex)));
        CHECK(SUCCEEDED(g_device->CreateShaderResourceView(tex, nullptr, &srv)));
        if (target) CHECK(SUCCEEDED(g_device->CreateRenderTargetView(tex, nullptr, &rtv)));
    }
    ~Texture() { ReleaseComPtr(rtv); ReleaseComPtr(srv); ReleaseComPtr(tex); }
};

static ID3D11Buffer* Constants(UINT size)
{
    ID3D11Buffer* cb = nullptr;
    D3D11_BUFFER_DESC desc{};
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.ByteWidth = size;
    CHECK(SUCCEEDED(g_device->CreateBuffer(&desc, nullptr, &cb)));
    return cb;
}

static int confirmations = 0;
static DWORD WINAPI PadRumble(DWORD index, TsrXInputVibration* state)
{
    CHECK(index == 2);
    if (state->wLeftMotorSpeed) ++confirmations;
    return ERROR_SUCCESS;
}

static WORD buttons = 0;
static DWORD WINAPI PadState(DWORD index, TsrXInputState* state)
{
    if (index != 2) return ERROR_DEVICE_NOT_CONNECTED;
    state->Gamepad.wButtons = buttons;
    return ERROR_SUCCESS;
}

static void HoldSticks(bool expected)
{
    const ULONGLONG now = GetTickCount64();
    buttons = 0x00c0;
    PollRuntimeToggle(now);
    PollRuntimeToggle(now + 799);
    CHECK(g_cfg.enable != expected);
    PollRuntimeToggle(now + 800);
    PollRuntimeToggle(now + 1800);
    CHECK(g_cfg.enable == expected);
    buttons = 0;
    PollRuntimeToggle(now + 1801);
}

static int nativeCalls = 0;
static ID3D11ShaderResourceView* compositeInput = nullptr;
static void STDMETHODCALLTYPE GameDraw(ID3D11DeviceContext* ctx, UINT, UINT)
{
    if (tl_psHash == kHashTaa || tl_psHash == kHashTaaNoVel) ++nativeCalls;
    else
    {
        ID3D11ShaderResourceView* srv = nullptr;
        ctx->PSGetShaderResources(0, 1, &srv);
        CHECK(srv == compositeInput);
        ReleaseComPtr(srv);
    }
}

// Captured Steam cb0[31] trace, starting on an ambiguous entry. Values in
// columns 3 and 4 are the corresponding raster offsets, not frame deltas.
static const float phases[][4] = {
    {-.5f, -.33f, .375f, -.055f}, {.8125f, -.33f, -.4375f, -.385f},
    {-.4375f, .55f, 0, .165f}, {.25f, -.33f, -.25f, -.165f},
    {-.5f, .55f, .25f, .385f}, {.625f, -.33f, -.375f, .055f},
    {-.5f, -.33f, .125f, -.275f}, {.25f, .55f, -.125f, .275f},
};

static float Half(uint16_t h)
{
    const int exponent = (h >> 10) & 31;
    CHECK(exponent != 31);
    float v = std::ldexp(float((h & 1023) + (exponent ? 1024 : 0)), exponent ? exponent - 25 : -24);
    return (h & 32768) ? -v : v;
}

int main()
{
    g_log = fopen("tsr-test.log", "w");
    for (int start = 0; start < 8; ++start)
    {
        JitterPhase phase;
        bool gap;
        float x, y;
        CHECK(!phase.Decode(0, 0, x, y, gap));
        for (int n = 0; n < 16; ++n)
        {
            const auto& p = phases[(start + n) % 8];
            const bool known = phase.Decode(p[0], p[1], x, y, gap);
            CHECK(!gap);
            if (!n && (start == 0 || start == 6)) CHECK(!known);
            else CHECK(known && std::abs(x-p[2]) < .001f && std::abs(y-p[3]) < .001f);
        }
        CHECK(!phase.Decode(0, 0, x, y, gap) && gap);
    }
    CHECK(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &g_device, nullptr, &g_context)));
    auto* ctx = g_context;
    g_swapOutW = W*2; g_swapOutH = H*2;
    o_Draw = GameDraw;
    o_Dispatch = [](ID3D11DeviceContext*, UINT, UINT, UINT) {};
    o_Present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT { return S_OK; };
    g_xinputInit = true;
    g_xinputApiCount = 2;
    g_xinputApis[0].getState = g_xinputApis[1].getState = PadState;
    g_xinputApis[0].setState = g_xinputApis[1].setState = PadRumble;
    buttons = 0x0010; // Start alone must never flip the switch.
    PollRuntimeToggle(100);
    PollRuntimeToggle(1100);
    CHECK(g_cfg.enable && confirmations == 0);
    buttons = 0;
    Texture depth(DXGI_FORMAT_R32_FLOAT), mv(DXGI_FORMAT_R16G16_FLOAT);
    Texture scene(DXGI_FORMAT_R8G8B8A8_UNORM), taa(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, true);
    Texture screen(DXGI_FORMAT_R8G8B8A8_UNORM, W*2, H*2, true);
    Texture ids(DXGI_FORMAT_R8G8B8A8_UNORM, W, H, true);
    Texture hdrScene(DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, true);
    Texture hdrScreen(DXGI_FORMAT_R16G16B16A16_FLOAT, W*2, H*2, true);
    auto* taaCb = Constants(544);
    auto* sdrCb = Constants(48);
    auto* hdrCb = Constants(32);
    ID3D11Texture2D* readback = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    hdrScreen.tex->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.BindFlags = 0;
    CHECK(SUCCEEDED(g_device->CreateTexture2D(&desc, nullptr, &readback)));

    auto frame = [&](int index, bool expectTsr, int blue, float z = 0.5f, bool captureDepth = true,
                     uint32_t swap = kHashSwapchainB, float scale = 1.f, bool moving = false, int renderId = -1)
    {
        const auto& p = phases[index % 8];
        const bool raw = g_cfg.bypassGameTaa;
        uint32_t pixels[H][W], velocity[H][W]{};
        float depths[H][W];
        for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x)
        {
            // A stationary ramp sampled at different projection phases.
            if (moving) velocity[y][x] = 0x2800; // half float 1/32 UV to the right
            int r = lroundf(7 * (x + .5f - (raw ? p[2] : 0)) / scale);
            int g = lroundf(9 * (y + .5f - (raw ? p[3] : 0)) / scale);
            pixels[y][x] = (x < W * scale && y < H * scale)
                ? r | (g << 8) | (blue << 16) | 0xff000000u : 0xffffffffu;
            depths[y][x] = z;
        }
        ctx->UpdateSubresource(scene.tex, 0, nullptr, pixels, W*4, 0);
        ctx->UpdateSubresource(depth.tex, 0, nullptr, depths, W*4, 0);
        ctx->UpdateSubresource(mv.tex, 0, nullptr, velocity, W*4, 0);
        if (captureDepth)
        {
            tl_csHash = kHashDepthMvCS;
            ctx->CSSetShaderResources(1, 1, &depth.srv);
            hk_Dispatch(ctx, 1, 1, 1);
        }
        tl_psHash = kHashTaa;
        ID3D11ShaderResourceView* inputs[] = { mv.srv, scene.srv };
        ctx->OMSetRenderTargets(1, &taa.rtv, nullptr);
        ctx->PSSetShaderResources(0, 2, inputs);
        if (renderId >= 0)
        {
            // Place a narrow actor at the active center. Reusing the current
            // DRS extent for last frame would misclassify it as background.
            uint32_t mask[H][W]{};
            const int center = int(W * scale * .5f);
            for (auto& row : mask) for (int x = center-1; x <= center+1; ++x)
                row[x] = uint32_t(renderId) << 24;
            ctx->UpdateSubresource(ids.tex, 0, nullptr, mask, W*4, 0);
            ctx->PSSetShaderResources(4, 1, &ids.srv);
        }
        float constants[136]{};
        constants[124] = p[0]; constants[125] = p[1]; constants[126] = 1.f;
        ctx->UpdateSubresource(taaCb, 0, nullptr, constants, 0, 0);
        ctx->PSSetConstantBuffers(0, 1, &taaCb);
        const int before = nativeCalls;
        hk_Draw(ctx, 3, 0);
        CHECK(nativeCalls == before + !(expectTsr && raw));
        CHECK(g_idsCapturedThisFrame == (expectTsr && raw && renderId >= 0));
        if (renderId >= 0)
        {
            // Recycle the game's target immediately. The swapchain resolve
            // must use the captured IDs, not this later content.
            ID3D11ShaderResourceView* empty = nullptr;
            ctx->PSSetShaderResources(4, 1, &empty);
            float clear[4]{};
            ctx->ClearRenderTargetView(ids.rtv, clear);
        }
        if (!raw) ctx->UpdateSubresource(taa.tex, 0, nullptr, pixels, W*4, 0);
        if (expectTsr)
        {
            CHECK(std::abs(g_jitterX - (raw ? p[2] : 0)) < .001f && std::abs(g_jitterY - (raw ? p[3] : 0)) < .001f);
            CHECK(hk_Present(nullptr, 0, DXGI_PRESENT_TEST) == S_OK);
        }
        tl_psHash = swap;
        const bool hdr = swap == kHashSwapchainA;
        auto* swapCb = hdr ? hdrCb : sdrCb;
        auto* source = hdr ? hdrScene.srv : taa.srv;
        if (hdr)
        {
            float color[] = {4.f, 1.5f, -.25f, 1.f};
            ctx->ClearRenderTargetView(hdrScene.rtv, color);
        }
        ctx->OMSetRenderTargets(1, hdr ? &hdrScreen.rtv : &screen.rtv, nullptr);
        ctx->PSSetShaderResources(0, 1, &source);
        float params[12] = {scale,scale,scale,scale,1,1,W,H,W*2,H*2};
        ctx->UpdateSubresource(swapCb, 0, nullptr, params, 0, 0);
        ctx->PSSetConstantBuffers(0, 1, &swapCb);
        const LONG dispatches = g_tsrDispatches;
        compositeInput = expectTsr ? g_tsr.histSrv[g_tsr.histRead ^ 1] : source;
        hk_Draw(ctx, 3, 0);
        hk_Draw(ctx, 3, 0); // repeated composite must not advance history twice
        CHECK(g_tsrDispatches == dispatches + expectTsr);
        ID3D11ShaderResourceView* restored[2]{};
        ctx->PSGetShaderResources(0, 2, restored);
        CHECK(restored[0] == source && restored[1] == scene.srv);
        for (auto* srv : restored) srv->Release();
        ID3D11Buffer* restoredCb = nullptr;
        ctx->PSGetConstantBuffers(0, 1, &restoredCb);
        CHECK(restoredCb == swapCb);
        restoredCb->Release();
        int result = -1;
        if (expectTsr)
        {
            ctx->CopyResource(readback, g_tsr.hist[g_tsr.histRead]);
            D3D11_MAPPED_SUBRESOURCE m{};
            CHECK(SUCCEEDED(ctx->Map(readback, 0, D3D11_MAP_READ, 0, &m)));
            auto* pixel = (uint16_t*)((char*)m.pData + m.RowPitch * H + W * 8);
            float r = Half(pixel[0]), g = Half(pixel[1]), b = Half(pixel[2]);
            Log("phase %d: %.4f %.4f %.4f", index, r, g, b);
            if (hdr)
            {
                CHECK(std::abs(r-4.f) < .01f && std::abs(g-1.5f) < .01f && std::abs(b+.25f) < .01f);
            }
            else
            {
                // Keep the input ramp fixed and shift history one render pixel left.
                CHECK(std::abs(r*255 - (7 * (W + .5f) * .5f - (moving ? 6 : 0))) < 2);
                CHECK(std::abs(g*255 - 9 * (H + .5f) * .5f) < 2);
                result = lroundf(b*255);
            }
            ctx->Unmap(readback, 0);
        }
        CHECK(hk_Present(nullptr, 0, 0) == S_OK);
        return result;
    };

    frame(0, false, 0); // unknown phase and SDR warmup: original draw
    CHECK(frame(1, true, 100) == 100);
    CHECK(frame(2, true, 105) < 104); // previous frame actually contributed
    CHECK(frame(3, true, 105, .1f) == 105); // disocclusion
    for (int i = 4; i <= 8; ++i) frame(i, true, 105);
    frame(9, true, 105, .5f, true, kHashSwapchainB, 1.f, true);
    HoldSticks(false);
    frame(1, false, 0);
    frame(2, false, 0);
    HoldSticks(true);
    frame(3, false, 0);
    CHECK(frame(4, true, 103) == 103); // no history from before toggle
    frame(5, true, 103, .5f, true, kHashSwapchainB, .75f);
    frame(6, false, 0, .5f, false);
    frame(7, false, 0, .5f, true, kHashSwapchainA);
    frame(0, true, 0, .5f, true, kHashSwapchainA);
    frame(1, true, 0, .5f, true, kHashSwapchainA, .75f);
    const int before = confirmations;
    HoldSticks(false);
    CHECK(confirmations == before + 1);
    frame(2, false, 0, .5f, true, kHashSwapchainA);
    HoldSticks(true);
    frame(3, false, 0, .5f, true, kHashSwapchainA);
    CHECK(confirmations == before + 1); // no success signal until TSR presents
    frame(4, true, 0, .5f, true, kHashSwapchainA);
    CHECK(confirmations == before + 2);
    CHECK(frame(5, true, 100) == 100); // no HDR history mixed into SDR
    frame(7, false, 0); // out-of-sequence delta
    frame(0, true, 100);
    frame(1, true, 100);
    frame(1, false, 100); // repeated stale CB must not keep bypassing TAA
    frame(2, true, 100);
    HoldSticks(false);
    g_cfg.bypassGameTaa = false;
    HoldSticks(true);
    frame(3, true, 100); // optional post-TAA upscale, no jitter correction
    HoldSticks(false);
    g_cfg.bypassGameTaa = true;
    HoldSticks(true);
    frame(3, false, 0);
    auto withId = [&](int phase, int blue, int id, float scale = 1.f) {
        return frame(phase, true, blue, .5f, true, kHashSwapchainB, scale, false, id);
    };
    // Same depth, velocity and similar colors: only the render ID can tell
    // scenery from the player. Keep static blending on scenery, use the
    // native 40% current-frame weight on the player even through DRS changes.
    CHECK(withId(4, 100, 0) == 100);
    CHECK(withId(5, 105, 0) < 102);
    CHECK(withId(6, 105, 255) == 105);
    CHECK(withId(7, 100, 255, .75f) == 103);
    CHECK(withId(0, 100, 0) == 100);
    CHECK(withId(1, 105, 150) == 105);
    CHECK(withId(2, 100, 150) == 102);
    // Missing tag input must not pair stale IDs with a later RGB history.
    CHECK(frame(3, true, 105) < 104);
    CHECK(withId(4, 105, 255) < 105);

    CHECK(g_tsrFails == 0);
    Log("PASS");
    ctx->ClearState();
    ReleaseDeviceState();
    readback->Release(); taaCb->Release(); sdrCb->Release(); hdrCb->Release();
    ctx->Release(); g_device->Release();
    fclose(g_log);
}
