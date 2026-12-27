#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
using Microsoft::WRL::ComPtr;

int main() {
    HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto compile = compiler ? reinterpret_cast<decltype(&D3DCompileFromFile)>(
        GetProcAddress(compiler, "D3DCompileFromFile")) : nullptr;
    if (!compile) {
        std::fprintf(stderr, "Windows shader compiler unavailable.\n");
        return 1;
    }
    const char* entries[] = {"VSMain", "PSMain"};
    const char* profiles[] = {"vs_5_0", "ps_5_0"};
    for (int i = 0; i < 2; ++i) {
        ComPtr<ID3DBlob> code, errors;
        HRESULT hr = compile(L"SSRT.hlsl", nullptr, nullptr, entries[i], profiles[i],
            D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
        if (errors) std::fprintf(stderr, "%.*s", static_cast<int>(errors->GetBufferSize()),
            static_cast<const char*>(errors->GetBufferPointer()));
        if (FAILED(hr)) return 1;
        std::printf("Validated %s (%s)\n", entries[i], profiles[i]);
    }
    return 0;
}
