#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include <mmsystem.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "winmm.lib")

using Microsoft::WRL::ComPtr;

namespace {
    // --- Settings (can also be overridden via optional foxy.ini) ---
    int g_chance_denominator = 1800;      // 1 in 1,800 per second (~30 min average)
    ULONGLONG g_duration_ms = 900;         // Total jumpscare duration
    bool g_allow_f9_test_hotkey = false;   // Set true in foxy.ini while testing!

    // --- Runtime state ---
    std::wstring g_mod_dir;
    std::atomic<bool> g_running{ false };
    std::atomic<bool> g_active{ false };
    std::atomic<ULONGLONG> g_start_ms{ 0 };
    std::thread g_roll_thread;

    // --- D3D11 resources ---
    ComPtr<ID3D11Device> g_device;
    ComPtr<ID3D11DeviceContext> g_context;
    ComPtr<ID3D11VertexShader> g_vs;
    ComPtr<ID3D11PixelShader> g_ps;
    ComPtr<ID3D11SamplerState> g_sampler;
    ComPtr<ID3D11BlendState> g_blend;
    ComPtr<ID3D11RasterizerState> g_raster;
    ComPtr<ID3D11DepthStencilState> g_depth;

    struct AnimFrame {
        ComPtr<ID3D11ShaderResourceView> srv;
        UINT delay_ms = 50;
    };
    std::vector<AnimFrame> g_frames;
    UINT g_total_anim_ms = 0;

    const char* kShaderSrc = R"(
        struct VSOut {
            float4 pos : SV_POSITION;
            float2 uv  : TEXCOORD0;
        };

        VSOut VSMain(uint id : SV_VertexID) {
            VSOut o;
            float2 uv = float2((id << 1) & 2, id & 2);
            o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
            o.uv = uv;
            return o;
        }

        Texture2D tex0 : register(t0);
        SamplerState samp0 : register(s0);

        float4 PSMain(VSOut i) : SV_TARGET {
            return tex0.Sample(samp0, i.uv);
        }
    )";

    std::wstring ModFilePath(const wchar_t* filename) {
        if (g_mod_dir.empty()) return std::wstring(filename);
        return g_mod_dir + L"\\" + filename;
    }

    void LoadIniSettings() {
        std::wstring iniPath = ModFilePath(L"foxy.ini");
        g_chance_denominator = GetPrivateProfileIntW(L"Settings", L"ChanceDenominator", g_chance_denominator, iniPath.c_str());
        if (g_chance_denominator < 1) g_chance_denominator = 1;
        g_duration_ms = GetPrivateProfileIntW(L"Settings", L"DurationMs", static_cast<INT>(g_duration_ms), iniPath.c_str());
        g_allow_f9_test_hotkey = GetPrivateProfileIntW(L"Settings", L"EnableF9Test", g_allow_f9_test_hotkey ? 1 : 0, iniPath.c_str()) != 0;
    }

    void TriggerJumpscare() {
        g_start_ms.store(GetTickCount64(), std::memory_order_relaxed);
        g_active.store(true, std::memory_order_release);

        std::wstring wavPath = ModFilePath(L"foxy_scream.wav");
        std::thread([wavPath]() {
            PlaySoundW(wavPath.c_str(), nullptr, SND_FILENAME | SND_NODEFAULT);
        }).detach();
    }

    bool LoadImageFrames(const std::wstring& filepath) {
        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            return false;
        }

        ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromFilename(filepath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder))) {
            return false;
        }

        UINT frameCount = 0;
        decoder->GetFrameCount(&frameCount);
        if (frameCount == 0) return false;

        g_frames.clear();
        g_total_anim_ms = 0;

        for (UINT idx = 0; idx < frameCount; ++idx) {
            ComPtr<IWICBitmapFrameDecode> frame;
            if (FAILED(decoder->GetFrame(idx, &frame))) continue;

            UINT delayMs = 50;
            ComPtr<IWICMetadataQueryReader> meta;
            if (SUCCEEDED(frame->GetMetadataQueryReader(&meta))) {
                PROPVARIANT prop;
                PropVariantInit(&prop);
                if (SUCCEEDED(meta->GetMetadataByName(L"/grctlext/Delay", &prop)) && prop.vt == VT_UI2) {
                    delayMs = prop.uiVal * 10;
                    if (delayMs < 16) delayMs = 40;
                }
                PropVariantClear(&prop);
            }

            ComPtr<IWICFormatConverter> converter;
            if (FAILED(factory->CreateFormatConverter(&converter))) continue;

            if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                continue;
            }

            UINT w = 0, h = 0;
            converter->GetSize(&w, &h);
            std::vector<BYTE> pixels(w * h * 4);
            if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(pixels.size()), pixels.data()))) {
                continue;
            }

            D3D11_TEXTURE2D_DESC td{};
            td.Width = w;
            td.Height = h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_IMMUTABLE;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = pixels.data();
            init.SysMemPitch = w * 4;

            ComPtr<ID3D11Texture2D> tex;
            ComPtr<ID3D11ShaderResourceView> srv;
            if (SUCCEEDED(g_device->CreateTexture2D(&td, &init, &tex)) &&
                SUCCEEDED(g_device->CreateShaderResourceView(tex.Get(), nullptr, &srv))) {
                g_frames.push_back({ srv, delayMs });
                g_total_anim_ms += delayMs;
            }
        }

        return !g_frames.empty();
    }

    void InitOverlayPipeline() {
        ComPtr<ID3DBlob> vsBlob, psBlob;
        if (FAILED(D3DCompile(kShaderSrc, strlen(kShaderSrc), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsBlob, nullptr))) return;
        if (FAILED(D3DCompile(kShaderSrc, strlen(kShaderSrc), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psBlob, nullptr))) return;

        g_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &g_vs);
        g_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &g_ps);

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g_device->CreateSamplerState(&sd, &g_sampler);

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_device->CreateBlendState(&bd, &g_blend);

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        g_device->CreateRasterizerState(&rd, &g_raster);

        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = FALSE;
        g_device->CreateDepthStencilState(&dsd, &g_depth);

        if (!LoadImageFrames(ModFilePath(L"foxy_jumpscare.gif"))) {
            if (!LoadImageFrames(ModFilePath(L"foxy_jumpscare.png"))) {
                LoadImageFrames(ModFilePath(L"foxy_jumpscare.jpg"));
            }
        }
    }

    void RollLoop() {
        std::random_device rd;
        std::mt19937 rng(rd());
        std::uniform_int_distribution<int> dist(1, g_chance_denominator);

        using clock = std::chrono::steady_clock;
        auto nextTick = clock::now() + std::chrono::seconds(1);

        while (g_running.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_until(nextTick);
            nextTick += std::chrono::seconds(1);
            if (!g_running.load(std::memory_order_relaxed)) break;

            if (!g_active.load(std::memory_order_acquire) && dist(rng) == 1) {
                TriggerJumpscare();
            }
        }
    }
}

extern "C" __declspec(dllexport) void Init() {
    LoadIniSettings();
    g_running.store(true, std::memory_order_release);
    g_roll_thread = std::thread(RollLoop);
}

extern "C" __declspec(dllexport) void D3DInit(IDXGISwapChain* swapChain, ID3D11Device* device, ID3D11DeviceContext* deviceContext) {
    (void)swapChain;
    g_device = device;
    g_context = deviceContext;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    InitOverlayPipeline();
}

extern "C" __declspec(dllexport) void OnFrame(IDXGISwapChain* swapChain) {
    static bool wasF9Down = false;
    bool isF9Down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (g_allow_f9_test_hotkey && isF9Down && !wasF9Down) {
        TriggerJumpscare();
    }
    wasF9Down = isF9Down;

    if (!g_active.load(std::memory_order_acquire) || g_frames.empty() || !g_context || !swapChain) {
        return;
    }

    ULONGLONG elapsed = GetTickCount64() - g_start_ms.load(std::memory_order_relaxed);
    if (elapsed >= g_duration_ms) {
        g_active.store(false, std::memory_order_release);
        return;
    }

    ID3D11ShaderResourceView* activeSrv = g_frames[0].srv.Get();
    if (g_frames.size() > 1 && g_total_anim_ms > 0) {
        UINT t = static_cast<UINT>(elapsed % g_total_anim_ms);
        UINT acc = 0;
        for (const auto& f : g_frames) {
            acc += f.delay_ms;
            if (t < acc) {
                activeSrv = f.srv.Get();
                break;
            }
        }
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return;

    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(g_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &rtv))) return;

    D3D11_TEXTURE2D_DESC bbDesc{};
    backBuffer->GetDesc(&bbDesc);

    ComPtr<ID3D11RenderTargetView> oldRTV;
    ComPtr<ID3D11DepthStencilView> oldDSV;
    g_context->OMGetRenderTargets(1, &oldRTV, &oldDSV);

    ComPtr<ID3D11BlendState> oldBlend;
    FLOAT oldBlendFactor[4]{};
    UINT oldSampleMask = 0;
    g_context->OMGetBlendState(&oldBlend, oldBlendFactor, &oldSampleMask);

    ComPtr<ID3D11DepthStencilState> oldDepth;
    UINT oldStencilRef = 0;
    g_context->OMGetDepthStencilState(&oldDepth, &oldStencilRef);

    ComPtr<ID3D11RasterizerState> oldRaster;
    g_context->RSGetState(&oldRaster);

    D3D11_VIEWPORT oldVP{};
    UINT numVP = 1;
    g_context->RSGetViewports(&numVP, &oldVP);

    D3D11_PRIMITIVE_TOPOLOGY oldTopo{};
    g_context->IAGetPrimitiveTopology(&oldTopo);

    ComPtr<ID3D11InputLayout> oldLayout;
    g_context->IAGetInputLayout(&oldLayout);

    ComPtr<ID3D11VertexShader> oldVS;
    ComPtr<ID3D11PixelShader> oldPS;
    g_context->VSGetShader(&oldVS, nullptr, nullptr);
    g_context->PSGetShader(&oldPS, nullptr, nullptr);

    ComPtr<ID3D11ShaderResourceView> oldSRV;
    g_context->PSGetShaderResources(0, 1, &oldSRV);

    ComPtr<ID3D11SamplerState> oldSamp;
    g_context->PSGetSamplers(0, 1, &oldSamp);

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(bbDesc.Width), static_cast<float>(bbDesc.Height), 0.0f, 1.0f };
    g_context->RSSetViewports(1, &vp);
    g_context->RSSetState(g_raster.Get());
    g_context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    float blendFactor[4] = { 0, 0, 0, 0 };
    g_context->OMSetBlendState(g_blend.Get(), blendFactor, 0xFFFFFFFF);
    g_context->OMSetDepthStencilState(g_depth.Get(), 0);
    g_context->IASetInputLayout(nullptr);
    g_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_context->VSSetShader(g_vs.Get(), nullptr, 0);
    g_context->PSSetShader(g_ps.Get(), nullptr, 0);
    g_context->PSSetShaderResources(0, 1, &activeSrv);
    g_context->PSSetSamplers(0, 1, g_sampler.GetAddressOf());
    g_context->Draw(3, 0);

    g_context->PSSetSamplers(0, 1, oldSamp.GetAddressOf());
    g_context->PSSetShaderResources(0, 1, oldSRV.GetAddressOf());
    g_context->PSSetShader(oldPS.Get(), nullptr, 0);
    g_context->VSSetShader(oldVS.Get(), nullptr, 0);
    g_context->IASetInputLayout(oldLayout.Get());
    g_context->IASetPrimitiveTopology(oldTopo);
    g_context->RSSetViewports(1, &oldVP);
    g_context->RSSetState(oldRaster.Get());
    g_context->OMSetDepthStencilState(oldDepth.Get(), oldStencilRef);
    g_context->OMSetBlendState(oldBlend.Get(), oldBlendFactor, oldSampleMask);
    g_context->OMSetRenderTargets(1, oldRTV.GetAddressOf(), oldDSV.Get());
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        wchar_t dllPath[MAX_PATH]{};
        if (GetModuleFileNameW(hModule, dllPath, MAX_PATH) > 0) {
            std::wstring fullPath(dllPath);
            size_t slashPos = fullPath.find_last_of(L"\\/");
            if (slashPos != std::wstring::npos) {
                g_mod_dir = fullPath.substr(0, slashPos);
            }
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        g_running.store(false, std::memory_order_release);
        if (g_roll_thread.joinable()) {
            g_roll_thread.join();
        }
    }
    return TRUE;
}