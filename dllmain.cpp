#pragma comment(lib, "user32.lib")
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define D3D11CreateDevice SDK_D3D11CreateDevice
#define D3D11CreateDeviceAndSwapChain SDK_D3D11CreateDeviceAndSwapChain
#include <d3d11.h>
#undef D3D11CreateDevice
#undef D3D11CreateDeviceAndSwapChain
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <string>

using Microsoft::WRL::ComPtr;
static HMODULE selfModule;
static thread_local bool internalDraw = false;
static std::mutex hookMutex, depthMutex, renderMutex;
static std::unordered_map<void**, void*> originals;

// Patch only the interface method slot. Remember the original per vtable.
static void Hook(void* object, size_t index, void* replacement) {
    if (!object) return;
    auto slot = &(*reinterpret_cast<void***>(object))[index];
    std::lock_guard<std::mutex> lock(hookMutex);
    if (originals.count(slot)) return;
    DWORD protection;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &protection)) return;
    originals[slot] = *slot;
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), replacement);
    DWORD ignored;
    VirtualProtect(slot, sizeof(void*), protection, &ignored);
}
template<class T> static T Original(void* object, size_t index) {
    auto slot = &(*reinterpret_cast<void***>(object))[index];
    std::lock_guard<std::mutex> lock(hookMutex);
    auto it = originals.find(slot);
    return it == originals.end() ? nullptr : reinterpret_cast<T>(it->second);
}
static void Log(const char* message) {
    OutputDebugStringA("[SSRT] ");
    OutputDebugStringA(message);
    OutputDebugStringA("\n");
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(selfModule, path, MAX_PATH)) return;
    std::wstring file(path);
    auto slash = file.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    file.resize(slash + 1);
    file += L"SSRT.log";
    HANDLE h = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(h, message, static_cast<DWORD>(strlen(message)), &written, nullptr);
    WriteFile(h, "\r\n", 2, &written, nullptr);
    CloseHandle(h);
}
static HMODULE SystemLibrary(const wchar_t* name) {
    wchar_t path[MAX_PATH];
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n >= MAX_PATH) return nullptr;
    std::wstring full(path);
    full += L"\\";
    full += name;
    return LoadLibraryW(full.c_str());
}
static HMODULE RealD3D() {
    static HMODULE module = SystemLibrary(L"d3d11.dll");
    return module;
}
static FARPROC RealProc(const char* name) {
    return RealD3D() ? GetProcAddress(RealD3D(), name) : nullptr;
}

// Retain recent depth textures, selecting a full-size one at presentation.
static std::vector<ComPtr<ID3D11Texture2D>> depths;
static void RememberDepth(ID3D11DepthStencilView* view) {
    if (!view || internalDraw) return;
    ComPtr<ID3D11Resource> resource;
    ComPtr<ID3D11Texture2D> texture;
    view->GetResource(&resource);
    if (FAILED(resource.As(&texture))) return;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1) return;
    std::lock_guard<std::mutex> lock(depthMutex);
    auto it = std::find_if(depths.begin(), depths.end(),
        [&](const auto& p) { return p.Get() == texture.Get(); });
    if (it != depths.end()) depths.erase(it);
    depths.push_back(texture);
    if (depths.size() > 16) depths.erase(depths.begin());
}
using OMSet = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
    ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
static void STDMETHODCALLTYPE OnOMSet(ID3D11DeviceContext* ctx, UINT n,
    ID3D11RenderTargetView* const* rt, ID3D11DepthStencilView* depth) {
    auto fn = Original<OMSet>(ctx, 33);
    RememberDepth(depth);
    if (fn) fn(ctx, n, rt, depth);
}
using OMSetUAV = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
    ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT,
    ID3D11UnorderedAccessView* const*, const UINT*);
static void STDMETHODCALLTYPE OnOMSetUAV(ID3D11DeviceContext* ctx, UINT n,
    ID3D11RenderTargetView* const* rt, ID3D11DepthStencilView* depth,
    UINT start, UINT count, ID3D11UnorderedAccessView* const* uav, const UINT* initial) {
    auto fn = Original<OMSetUAV>(ctx, 34);
    RememberDepth(depth);
    if (fn) fn(ctx, n, rt, depth, start, count, uav, initial);
}

static std::wstring IniPath() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(selfModule, path, MAX_PATH);
    std::wstring p(path);
    auto slash = p.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? L"" : p.substr(0, slash + 1)) + L"SSRT.ini";
}
static float Setting(const wchar_t* key, const wchar_t* fallback, const std::wstring& path) {
    wchar_t value[64]{};
    GetPrivateProfileStringW(L"SSRT", key, fallback, value, 64, path.c_str());
    return static_cast<float>(_wtof(value));
}
struct Parameters {
    float width, height, nearZ, farZ;
    float tanHalfFov, reverseZ, strength, radius;
};
struct Renderer {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> deferred;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Texture2D> color, depth;
    ComPtr<ID3D11ShaderResourceView> colorSRV, depthSRV;
    UINT width = 0, height = 0;
    DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN, depthFormat = DXGI_FORMAT_UNKNOWN;
    bool attempted = false;
    Parameters params{};
    void Reset() { *this = Renderer{}; }
} static renderer;

static DXGI_FORMAT DepthTypeless(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
static DXGI_FORMAT DepthView(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}
static bool InitShaders(ID3D11Device* dev) {
    static HMODULE compiler = SystemLibrary(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<decltype(&D3DCompile)>(
        GetProcAddress(compiler, "D3DCompile")) : nullptr;
    HRSRC res = FindResourceA(selfModule, MAKEINTRESOURCEA(101), RT_RCDATA);
    if (!compile || !res) return false;
    HGLOBAL data = LoadResource(selfModule, res);
    const void* source = LockResource(data);
    SIZE_T size = SizeofResource(selfModule, res);
    if (!source || !size) return false;
    auto build = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& blob) {
        ComPtr<ID3DBlob> errors;
        HRESULT hr = compile(source, size, "SSRT.hlsl", nullptr, nullptr, entry, target,
            D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            &blob, &errors);
        if (FAILED(hr) && errors) OutputDebugStringA(
            static_cast<const char*>(errors->GetBufferPointer()));
        return SUCCEEDED(hr);
    };
    ComPtr<ID3DBlob> vertex, pixel;
    if (!build("VSMain", "vs_5_0", vertex) || !build("PSMain", "ps_5_0", pixel)) return false;
    if (FAILED(dev->CreateVertexShader(vertex->GetBufferPointer(), vertex->GetBufferSize(),
            nullptr, &renderer.vs)) ||
        FAILED(dev->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(),
            nullptr, &renderer.ps))) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Parameters);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &renderer.cb)) ||
        FAILED(dev->CreateDeferredContext(0, &renderer.deferred))) return false;
    auto path = IniPath();
    renderer.params = {0, 0, std::max(0.001f, Setting(L"Near", L"0.1", path)),
        std::max(1.0f, Setting(L"Far", L"10000", path)),
        std::tan(std::clamp(Setting(L"VerticalFov", L"60", path), 10.0f, 150.0f) * 0.00872664626f),
        Setting(L"ReverseZ", L"0", path) != 0 ? 1.0f : 0.0f,
        std::clamp(Setting(L"Strength", L"0.7", path), 0.0f, 3.0f),
        std::max(0.01f, Setting(L"Radius", L"1.5", path))};
    return renderer.params.farZ > renderer.params.nearZ;
}
static bool EnsureTextures(const D3D11_TEXTURE2D_DESC& back, DXGI_FORMAT depthFmt) {
    if (renderer.width == back.Width && renderer.height == back.Height &&
        renderer.colorFormat == back.Format && renderer.depthFormat == depthFmt &&
        renderer.color && renderer.depth) return true;
    renderer.color.Reset(); renderer.depth.Reset();
    renderer.colorSRV.Reset(); renderer.depthSRV.Reset();
    renderer.width = renderer.height = 0;
    auto dev = renderer.device.Get();
    D3D11_TEXTURE2D_DESC d{};
    d.Width = back.Width; d.Height = back.Height;
    d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.Format = back.Format;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &renderer.color)) ||
        FAILED(dev->CreateShaderResourceView(renderer.color.Get(), nullptr, &renderer.colorSRV)))
        return false;
    d.Format = depthFmt;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &renderer.depth))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DepthView(depthFmt);
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    if (FAILED(dev->CreateShaderResourceView(renderer.depth.Get(), &sv, &renderer.depthSRV)))
        return false;
    renderer.width = back.Width; renderer.height = back.Height;
    renderer.colorFormat = back.Format; renderer.depthFormat = depthFmt;
    return true;
}
static bool DrawEffect(IDXGISwapChain* chain) {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11Texture2D> back, depth;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&dev))) ||
        FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
    D3D11_TEXTURE2D_DESC bd{};
    back->GetDesc(&bd);
    if (bd.SampleDesc.Count != 1 || bd.ArraySize != 1 ||
        (bd.Format != DXGI_FORMAT_R8G8B8A8_UNORM && bd.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
         bd.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && bd.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB))
        return false;
    DXGI_FORMAT df = DXGI_FORMAT_UNKNOWN;
    {
        std::lock_guard<std::mutex> lock(depthMutex);
        for (auto it = depths.rbegin(); it != depths.rend(); ++it) {
            D3D11_TEXTURE2D_DESC dd{};
            (*it)->GetDesc(&dd);
            ComPtr<ID3D11Device> owner;
            (*it)->GetDevice(&owner);
            auto fmt = DepthTypeless(dd.Format);
            if (owner.Get() == dev.Get() && dd.Width == bd.Width && dd.Height == bd.Height &&
                fmt != DXGI_FORMAT_UNKNOWN) {
                depth = *it; df = fmt; break;
            }
        }
    }
    if (!depth) {
        static bool reported = false;
        if (!reported) { Log("No matching depth texture yet."); reported = true; }
        return false;
    }
    if (renderer.device.Get() != dev.Get()) {
        renderer.Reset();
        renderer.device = dev;
    }
    if (!renderer.attempted) {
        renderer.attempted = true;
        if (!InitShaders(dev.Get())) {
            Log("Shader or device initialization failed.");
            return false;
        }
    }
    if (!renderer.vs || !renderer.ps || !renderer.deferred || !renderer.cb) return false;
    if (!EnsureTextures(bd, df)) return false;
    ComPtr<ID3D11RenderTargetView> target;
    if (FAILED(dev->CreateRenderTargetView(back.Get(), nullptr, &target))) return false;
    auto ctx = renderer.deferred.Get();
    ctx->ClearState();
    ctx->CopyResource(renderer.color.Get(), back.Get());
    ctx->CopyResource(renderer.depth.Get(), depth.Get());
    renderer.params.width = static_cast<float>(bd.Width);
    renderer.params.height = static_cast<float>(bd.Height);
    ctx->UpdateSubresource(renderer.cb.Get(), 0, nullptr, &renderer.params, 0, 0);
    ID3D11ShaderResourceView* srvs[] = {renderer.colorSRV.Get(), renderer.depthSRV.Get()};
    ID3D11Buffer* cb = renderer.cb.Get();
    ID3D11RenderTargetView* rtv = target.Get();
    D3D11_VIEWPORT vp{0, 0, static_cast<float>(bd.Width), static_cast<float>(bd.Height), 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(renderer.vs.Get(), nullptr, 0);
    ctx->PSSetShader(renderer.ps.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetShaderResources(0, 2, srvs);
    ctx->Draw(3, 0);
    ID3D11ShaderResourceView* none[2]{};
    ctx->PSSetShaderResources(0, 2, none);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ComPtr<ID3D11CommandList> commands;
    if (FAILED(ctx->FinishCommandList(FALSE, &commands))) return false;
    ComPtr<ID3D11DeviceContext> immediate;
    dev->GetImmediateContext(&immediate);
    immediate->ExecuteCommandList(commands.Get(), TRUE);
    static bool reported = false;
    if (!reported) { Log("Screen-space pass submitted."); reported = true; }
    return true;
}

using PresentFn = HRESULT (STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
static bool enabled = true, f2Down = false;
static HRESULT STDMETHODCALLTYPE OnPresent(IDXGISwapChain* chain, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST)) {
        std::unique_lock<std::mutex> lock(renderMutex, std::try_to_lock);
        if (lock.owns_lock()) {
            bool down = (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
            if (down && !f2Down) { enabled = !enabled; Log(enabled ? "Enabled" : "Disabled"); }
            f2Down = down;
            if (enabled) {
                internalDraw = true;
                DrawEffect(chain);
                internalDraw = false;
            }
        }
    }
    auto fn = Original<PresentFn>(chain, 8);
    return fn ? fn(chain, sync, flags) : E_FAIL;
}
static void InstallChain(IDXGISwapChain* chain) {
    Hook(chain, 8, reinterpret_cast<void*>(OnPresent));
}
using CreateSwapFn = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*,
    DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
static HRESULT STDMETHODCALLTYPE OnCreateSwap(IDXGIFactory* factory, IUnknown* device,
    DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** chain) {
    auto fn = Original<CreateSwapFn>(factory, 10);
    if (!fn) return E_FAIL;
    HRESULT hr = fn(factory, device, desc, chain);
    if (SUCCEEDED(hr) && chain) InstallChain(*chain);
    return hr;
}
using CreateHwndFn = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
    const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
    IDXGIOutput*, IDXGISwapChain1**);
static HRESULT STDMETHODCALLTYPE OnCreateHwnd(IDXGIFactory2* factory, IUnknown* device,
    HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output,
    IDXGISwapChain1** chain) {
    auto fn = Original<CreateHwndFn>(factory, 15);
    if (!fn) return E_FAIL;
    HRESULT hr = fn(factory, device, hwnd, desc, fullscreen, output, chain);
    if (SUCCEEDED(hr) && chain) InstallChain(*chain);
    return hr;
}
static void InstallDevice(ID3D11Device* device) {
    if (!device) return;
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (ctx) {
        Hook(ctx.Get(), 33, reinterpret_cast<void*>(OnOMSet));
        Hook(ctx.Get(), 34, reinterpret_cast<void*>(OnOMSetUAV));
    }
    ComPtr<IDXGIDevice> dxdev;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory> factory;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxdev))) &&
        SUCCEEDED(dxdev->GetAdapter(&adapter)) &&
        SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
        Hook(factory.Get(), 10, reinterpret_cast<void*>(OnCreateSwap));
        ComPtr<IDXGIFactory2> factory2;
        if (SUCCEEDED(factory.As(&factory2)))
            Hook(factory2.Get(), 15, reinterpret_cast<void*>(OnCreateHwnd));
    }
}

extern "C" HRESULT WINAPI D3D11CreateDevice(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driver,
    HMODULE software, UINT flags, const D3D_FEATURE_LEVEL* levels, UINT count,
    UINT sdk, ID3D11Device** device, D3D_FEATURE_LEVEL* level,
    ID3D11DeviceContext** context) {
    using Fn = decltype(&D3D11CreateDevice);
    auto fn = reinterpret_cast<Fn>(RealProc("D3D11CreateDevice"));
    if (!fn) return E_FAIL;
    ComPtr<ID3D11Device> local;
    HRESULT hr = fn(adapter, driver, software, flags, levels, count, sdk, &local, level, context);
    if (SUCCEEDED(hr)) {
        InstallDevice(local.Get());
        if (device) *device = local.Detach();
    }
    return hr;
}
extern "C" HRESULT WINAPI D3D11CreateDeviceAndSwapChain(IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driver, HMODULE software, UINT flags, const D3D_FEATURE_LEVEL* levels,
    UINT count, UINT sdk, const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** chain,
    ID3D11Device** device, D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    using Fn = decltype(&D3D11CreateDeviceAndSwapChain);
    auto fn = reinterpret_cast<Fn>(RealProc("D3D11CreateDeviceAndSwapChain"));
    if (!fn) return E_FAIL;
    ComPtr<ID3D11Device> local;
    HRESULT hr = fn(adapter, driver, software, flags, levels, count, sdk, desc,
        chain, &local, level, context);
    if (SUCCEEDED(hr)) {
        InstallDevice(local.Get());
        if (chain) InstallChain(*chain);
        if (device) *device = local.Detach();
    }
    return hr;
}
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        selfModule = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
