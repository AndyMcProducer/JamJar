#include "NativeGpuCameraPreview.h"

#if JUCE_WINDOWS

#ifndef NOMINMAX
 #define NOMINMAX
#endif

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

#ifdef min
 #undef min
#endif
#ifdef max
 #undef max
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <utility>

namespace ninjam
{
namespace
{

using Microsoft::WRL::ComPtr;

constexpr char vertexShaderSource[] = R"HLSL(
struct Input
{
    float2 position : POSITION;
    float2 texcoord : TEXCOORD0;
};

struct Output
{
    float4 position : SV_POSITION;
    float2 texcoord : TEXCOORD0;
};

Output main (Input input)
{
    Output output;
    output.position = float4 (input.position, 0.0, 1.0);
    output.texcoord = input.texcoord;
    return output;
}
)HLSL";

constexpr char pixelShaderSource[] = R"HLSL(
Texture2D yPlane : register (t0);
Texture2D uvPlane : register (t1);
SamplerState linearSampler : register (s0);

float4 main (float4 position : SV_POSITION, float2 texcoord : TEXCOORD0) : SV_TARGET
{
    // Camera NV12 samples use limited-range BT.601/709-style Y'CbCr. This
    // conversion gives a neutral, useful framing preview; it is not part of
    // the captured H.264 stream or any colour-managed export path.
    const float y = max (0.0, yPlane.Sample (linearSampler, texcoord).r - (16.0 / 255.0)) * 1.164383;
    const float2 uv = uvPlane.Sample (linearSampler, texcoord).rg - float2 (0.5, 0.5);
    const float3 rgb = float3 (y + 1.596027 * uv.y,
                               y - 0.391762 * uv.x - 0.812968 * uv.y,
                               y + 2.017232 * uv.x);
    return float4 (saturate (rgb), 1.0);
}
)HLSL";

struct PreviewVertex
{
    float x;
    float y;
    float u;
    float v;
};

constexpr std::array<PreviewVertex, 4> previewVertices
{
    PreviewVertex { -1.0f, -1.0f, 0.0f, 1.0f },
    PreviewVertex { -1.0f,  1.0f, 0.0f, 0.0f },
    PreviewVertex {  1.0f, -1.0f, 1.0f, 1.0f },
    PreviewVertex {  1.0f,  1.0f, 1.0f, 0.0f },
};

[[nodiscard]] juce::String hresultDetail (const char* operation, HRESULT result)
{
    return juce::String (operation) + " failed (0x"
         + juce::String::toHexString (static_cast<juce::int64> (static_cast<std::uint32_t> (result)))
         + ")";
}

} // namespace

struct NativeGpuCameraPreview::Impl final
{
    explicit Impl (NativeGpuCameraPreview& ownerIn)
        : owner (ownerIn)
    {
    }

    NativeGpuCameraPreview& owner;
    HWND window = nullptr;
    bool hardwareAvailable = false;
    bool requestedVisible = false;
    bool deviceLost = false;
    juce::String detail { "GPU preview has not been initialised." };
    std::shared_ptr<const video::MediaFoundationNv12PreviewFrame> latestFrame;
    std::uint64_t uploadedGeneration = 0;
    std::uint32_t uploadedWidth = 0;
    std::uint32_t uploadedHeight = 0;
    UINT targetWidth = 0;
    UINT targetHeight = 0;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swapChain;
    ComPtr<ID3D11RenderTargetView> renderTarget;
    ComPtr<ID3D11VertexShader> vertexShader;
    ComPtr<ID3D11PixelShader> pixelShader;
    ComPtr<ID3D11InputLayout> inputLayout;
    ComPtr<ID3D11Buffer> vertexBuffer;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Texture2D> yTexture;
    ComPtr<ID3D11Texture2D> uvTexture;
    ComPtr<ID3D11ShaderResourceView> yView;
    ComPtr<ID3D11ShaderResourceView> uvView;

    static LRESULT CALLBACK windowProc (HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
    {
        auto* self = reinterpret_cast<Impl*> (GetWindowLongPtrW (hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE)
        {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*> (lParam);
            self = create != nullptr ? static_cast<Impl*> (create->lpCreateParams) : nullptr;
            SetWindowLongPtrW (hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR> (self));
            if (self != nullptr)
                self->window = hwnd;
        }

        if (self == nullptr)
            return DefWindowProcW (hwnd, message, wParam, lParam);

        switch (message)
        {
            case WM_NCHITTEST: return HTTRANSPARENT;
            case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
            case WM_ERASEBKGND: return 1;

            case WM_SIZE:
                (void) self->resizeRenderTarget (LOWORD (lParam), HIWORD (lParam));
                return 0;

            case WM_PAINT:
            {
                PAINTSTRUCT paint {};
                BeginPaint (hwnd, &paint);
                (void) self->render();
                EndPaint (hwnd, &paint);
                return 0;
            }

            case WM_NCDESTROY:
                SetWindowLongPtrW (hwnd, GWLP_USERDATA, 0);
                self->window = nullptr;
                return DefWindowProcW (hwnd, message, wParam, lParam);

            default:
                return DefWindowProcW (hwnd, message, wParam, lParam);
        }
    }

    [[nodiscard]] bool createWindow()
    {
        if (window != nullptr)
            return true;

        // Register a private class for this renderer. The process id keeps
        // independently-running JamJar instances from fighting over a class
        // registration, while std::call_once keeps the class stable inside an
        // instance.
        WNDCLASSEXW windowClass {};
        windowClass.cbSize = sizeof (windowClass);
        windowClass.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
        windowClass.lpfnWndProc = windowProc;
        windowClass.hInstance = GetModuleHandleW (nullptr);
        windowClass.hCursor = LoadCursorW (nullptr, MAKEINTRESOURCEW (32512));

        static std::once_flag implementationClassOnce;
        static wchar_t implementationClassName[96] {};
        static ATOM implementationClassAtom = 0;
        std::call_once (implementationClassOnce, [&]
        {
            const auto processId = GetCurrentProcessId();
            swprintf_s (implementationClassName, L"JamJarNativeGpuCameraPreview_%lu",
                        static_cast<unsigned long> (processId));
            windowClass.lpszClassName = implementationClassName;
            implementationClassAtom = RegisterClassExW (&windowClass);
            if (implementationClassAtom == 0 && GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
                implementationClassAtom = 1;
        });

        if (implementationClassAtom == 0)
        {
            detail = "Could not register the native GPU preview implementation window class.";
            return false;
        }

        // HTTRANSPARENT below already preserves click-through behaviour. Do
        // not also use WS_EX_TRANSPARENT: that extended style can defer child
        // painting behind WebView2 and leave the newly shown swap chain black.
        window = CreateWindowExW (WS_EX_NOACTIVATE,
                                  implementationClassName,
                                  L"",
                                  WS_POPUP,
                                  0, 0, 1, 1,
                                  nullptr,
                                  nullptr,
                                  GetModuleHandleW (nullptr),
                                  this);
        if (window == nullptr)
        {
            detail = "Could not create the native GPU preview window.";
            return false;
        }

        // HWNDComponent takes ownership and reparents the window to the JUCE
        // top-level peer as the overlay becomes visible.
        owner.setHWND (window);
        return true;
    }

    [[nodiscard]] bool initialiseD3D()
    {
        constexpr std::array<D3D_FEATURE_LEVEL, 4> featureLevels
        {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };

        D3D_FEATURE_LEVEL selectedLevel {};
        const auto createDevice = [this, &selectedLevel] (const auto& levels)
        {
            return D3D11CreateDevice (nullptr,
                                      D3D_DRIVER_TYPE_HARDWARE,
                                      nullptr,
                                      D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                      levels.data(),
                                      static_cast<UINT> (levels.size()),
                                      D3D11_SDK_VERSION,
                                      &device,
                                      &selectedLevel,
                                      &context);
        };

        auto result = createDevice (featureLevels);
        // On systems whose runtime predates the 11.1 feature-level token,
        // D3D11CreateDevice returns E_INVALIDARG even when an otherwise valid
        // 11.0 hardware device exists. Retry with the portable 11.0 list
        // before declaring the GPU preview unavailable.
        if (result == E_INVALIDARG)
        {
            constexpr std::array<D3D_FEATURE_LEVEL, 3> fallbackFeatureLevels
            {
                D3D_FEATURE_LEVEL_11_0,
                D3D_FEATURE_LEVEL_10_1,
                D3D_FEATURE_LEVEL_10_0,
            };
            device.Reset();
            context.Reset();
            result = createDevice (fallbackFeatureLevels);
        }
        if (FAILED (result))
        {
            detail = hresultDetail ("Hardware D3D11 device creation", result);
            return false;
        }

        juce::ignoreUnused (selectedLevel);
        return createSwapChain();
    }

    [[nodiscard]] bool createSwapChain()
    {
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory> factory;
        HRESULT result = device.As (&dxgiDevice);
        if (SUCCEEDED (result))
            result = dxgiDevice->GetAdapter (&adapter);
        if (SUCCEEDED (result))
            result = adapter->GetParent (IID_PPV_ARGS (&factory));
        if (FAILED (result))
        {
            detail = hresultDetail ("DXGI factory discovery", result);
            return false;
        }

        DXGI_SWAP_CHAIN_DESC description {};
        description.BufferCount = 2;
        description.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        description.OutputWindow = window;
        description.SampleDesc.Count = 1;
        description.Windowed = TRUE;
        description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        result = factory->CreateSwapChain (device.Get(), &description, &swapChain);
        if (FAILED (result))
        {
            detail = hresultDetail ("D3D11 preview swap-chain creation", result);
            return false;
        }

        return createPipeline();
    }

    [[nodiscard]] bool compileShader (const char* source,
                                      const char* profile,
                                      ComPtr<ID3DBlob>& compiled,
                                      const char* label)
    {
        ComPtr<ID3DBlob> errors;
        const auto result = D3DCompile (source, std::strlen (source), label, nullptr, nullptr,
                                        "main", profile, D3DCOMPILE_ENABLE_STRICTNESS, 0,
                                        &compiled, &errors);
        if (FAILED (result))
        {
            detail = hresultDetail (label, result);
            if (errors != nullptr && errors->GetBufferPointer() != nullptr)
                detail << juce::String (juce::CharPointer_UTF8 (" — ")) << juce::String::fromUTF8 (
                    static_cast<const char*> (errors->GetBufferPointer()),
                    static_cast<int> (errors->GetBufferSize()));
            return false;
        }
        return true;
    }

    [[nodiscard]] bool createPipeline()
    {
        ComPtr<ID3DBlob> vertexBlob;
        ComPtr<ID3DBlob> pixelBlob;
        if (! compileShader (vertexShaderSource, "vs_4_0", vertexBlob, "GPU preview vertex shader")
            || ! compileShader (pixelShaderSource, "ps_4_0", pixelBlob, "GPU preview pixel shader"))
            return false;

        HRESULT result = device->CreateVertexShader (vertexBlob->GetBufferPointer(),
                                                     vertexBlob->GetBufferSize(), nullptr,
                                                     &vertexShader);
        if (SUCCEEDED (result))
            result = device->CreatePixelShader (pixelBlob->GetBufferPointer(),
                                                pixelBlob->GetBufferSize(), nullptr,
                                                &pixelShader);

        constexpr std::array<D3D11_INPUT_ELEMENT_DESC, 2> inputElements
        {{
            { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
              D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8,
              D3D11_INPUT_PER_VERTEX_DATA, 0 },
        }};
        if (SUCCEEDED (result))
            result = device->CreateInputLayout (inputElements.data(),
                                                static_cast<UINT> (inputElements.size()),
                                                vertexBlob->GetBufferPointer(),
                                                vertexBlob->GetBufferSize(), &inputLayout);

        D3D11_BUFFER_DESC vertexDescription {};
        vertexDescription.ByteWidth = static_cast<UINT> (sizeof (previewVertices));
        vertexDescription.Usage = D3D11_USAGE_IMMUTABLE;
        vertexDescription.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA vertexData {};
        vertexData.pSysMem = previewVertices.data();
        if (SUCCEEDED (result))
            result = device->CreateBuffer (&vertexDescription, &vertexData, &vertexBuffer);

        D3D11_SAMPLER_DESC samplerDescription {};
        samplerDescription.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDescription.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDescription.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDescription.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDescription.MaxLOD = D3D11_FLOAT32_MAX;
        if (SUCCEEDED (result))
            result = device->CreateSamplerState (&samplerDescription, &sampler);

        if (FAILED (result))
        {
            detail = hresultDetail ("GPU preview pipeline creation", result);
            return false;
        }

        RECT client {};
        GetClientRect (window, &client);
        return resizeRenderTarget (static_cast<UINT> (std::max (0L, client.right - client.left)),
                                   static_cast<UINT> (std::max (0L, client.bottom - client.top)));
    }

    [[nodiscard]] bool resizeRenderTarget (UINT width, UINT height)
    {
        if (swapChain == nullptr || width == 0 || height == 0)
            return true;
        if (width == targetWidth && height == targetHeight && renderTarget != nullptr)
            return true;

        context->OMSetRenderTargets (0, nullptr, nullptr);
        renderTarget.Reset();
        const auto resizeResult = swapChain->ResizeBuffers (0, width, height, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED (resizeResult))
        {
            handleRuntimeFailure ("GPU preview swap-chain resize", resizeResult);
            return false;
        }

        ComPtr<ID3D11Texture2D> backBuffer;
        auto result = swapChain->GetBuffer (0, IID_PPV_ARGS (&backBuffer));
        if (SUCCEEDED (result))
            result = device->CreateRenderTargetView (backBuffer.Get(), nullptr, &renderTarget);
        if (FAILED (result))
        {
            handleRuntimeFailure ("GPU preview render-target creation", result);
            return false;
        }

        targetWidth = width;
        targetHeight = height;
        return true;
    }

    [[nodiscard]] bool ensurePlaneTextures (std::uint32_t width, std::uint32_t height)
    {
        if (width == uploadedWidth && height == uploadedHeight
            && yTexture != nullptr && uvTexture != nullptr)
            return true;

        yTexture.Reset();
        uvTexture.Reset();
        yView.Reset();
        uvView.Reset();

        D3D11_TEXTURE2D_DESC yDescription {};
        yDescription.Width = width;
        yDescription.Height = height;
        yDescription.MipLevels = 1;
        yDescription.ArraySize = 1;
        yDescription.Format = DXGI_FORMAT_R8_UNORM;
        yDescription.SampleDesc.Count = 1;
        yDescription.Usage = D3D11_USAGE_DEFAULT;
        yDescription.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        auto result = device->CreateTexture2D (&yDescription, nullptr, &yTexture);

        auto uvDescription = yDescription;
        uvDescription.Width = width / 2u;
        uvDescription.Height = height / 2u;
        uvDescription.Format = DXGI_FORMAT_R8G8_UNORM;
        if (SUCCEEDED (result))
            result = device->CreateTexture2D (&uvDescription, nullptr, &uvTexture);

        D3D11_SHADER_RESOURCE_VIEW_DESC yViewDescription {};
        yViewDescription.Format = DXGI_FORMAT_R8_UNORM;
        yViewDescription.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        yViewDescription.Texture2D.MipLevels = 1;
        if (SUCCEEDED (result))
            result = device->CreateShaderResourceView (yTexture.Get(), &yViewDescription, &yView);

        auto uvViewDescription = yViewDescription;
        uvViewDescription.Format = DXGI_FORMAT_R8G8_UNORM;
        if (SUCCEEDED (result))
            result = device->CreateShaderResourceView (uvTexture.Get(), &uvViewDescription, &uvView);

        if (FAILED (result))
        {
            handleRuntimeFailure ("GPU preview NV12 texture creation", result);
            return false;
        }

        uploadedWidth = width;
        uploadedHeight = height;
        uploadedGeneration = 0;
        return true;
    }

    [[nodiscard]] bool uploadLatestFrame()
    {
        if (! hasValidPackedNv12Frame (latestFrame))
            return false;

        const auto width = latestFrame->width;
        const auto height = latestFrame->height;
        const auto yBytes = static_cast<std::size_t> (width) * height;
        const auto expectedBytes = yBytes + yBytes / 2u;
        if (latestFrame->nv12Bytes.size() != expectedBytes)
            return false;

        if (! ensurePlaneTextures (width, height))
            return false;

        if (uploadedGeneration == latestFrame->generation)
            return true;

        const auto* bytes = latestFrame->nv12Bytes.data();
        context->UpdateSubresource (yTexture.Get(), 0, nullptr, bytes, width, 0);
        context->UpdateSubresource (uvTexture.Get(), 0, nullptr, bytes + yBytes, width, 0);
        uploadedGeneration = latestFrame->generation;
        return true;
    }

    [[nodiscard]] static bool hasValidPackedNv12Frame (
        const std::shared_ptr<const video::MediaFoundationNv12PreviewFrame>& frame) noexcept
    {
        if (frame == nullptr || frame->generation == 0 || frame->width == 0 || frame->height == 0
            || (frame->width % 2u) != 0 || (frame->height % 2u) != 0)
            return false;

        // `width` is also the packed row pitch. Check the multiplication
        // before comparing sizes so even a malformed external snapshot cannot
        // wrap here and make the D3D upload read beyond its vector.
        const auto width = static_cast<std::size_t> (frame->width);
        const auto height = static_cast<std::size_t> (frame->height);
        if (height != 0 && width > std::numeric_limits<std::size_t>::max() / height)
            return false;

        const auto yBytes = width * height;
        if (yBytes > std::numeric_limits<std::size_t>::max() - yBytes / 2u)
            return false;

        return frame->nv12Bytes.size() == yBytes + yBytes / 2u;
    }

    [[nodiscard]] bool render()
    {
        if (! hardwareAvailable || deviceLost || context == nullptr || renderTarget == nullptr)
            return false;

        if (! uploadLatestFrame())
            return false;

        const float black[] { 0.0f, 0.0f, 0.0f, 1.0f };
        context->ClearRenderTargetView (renderTarget.Get(), black);

        const auto frameWidth = static_cast<float> (uploadedWidth);
        const auto frameHeight = static_cast<float> (uploadedHeight);
        const auto outputWidth = static_cast<float> (targetWidth);
        const auto outputHeight = static_cast<float> (targetHeight);
        if (frameWidth <= 0.0f || frameHeight <= 0.0f || outputWidth <= 0.0f || outputHeight <= 0.0f)
            return false;

        const auto scale = std::min (outputWidth / frameWidth, outputHeight / frameHeight);
        const auto viewportWidth = std::max (1.0f, frameWidth * scale);
        const auto viewportHeight = std::max (1.0f, frameHeight * scale);
        D3D11_VIEWPORT viewport {};
        viewport.TopLeftX = (outputWidth - viewportWidth) * 0.5f;
        viewport.TopLeftY = (outputHeight - viewportHeight) * 0.5f;
        viewport.Width = viewportWidth;
        viewport.Height = viewportHeight;
        viewport.MinDepth = 0.0f;
        viewport.MaxDepth = 1.0f;

        const UINT stride = sizeof (PreviewVertex);
        const UINT offset = 0;
        ID3D11ShaderResourceView* views[] { yView.Get(), uvView.Get() };
        ID3D11SamplerState* samplers[] { sampler.Get() };
        context->OMSetRenderTargets (1, renderTarget.GetAddressOf(), nullptr);
        context->RSSetViewports (1, &viewport);
        context->IASetInputLayout (inputLayout.Get());
        context->IASetPrimitiveTopology (D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        context->IASetVertexBuffers (0, 1, vertexBuffer.GetAddressOf(), &stride, &offset);
        context->VSSetShader (vertexShader.Get(), nullptr, 0);
        context->PSSetShader (pixelShader.Get(), nullptr, 0);
        context->PSSetShaderResources (0, 2, views);
        context->PSSetSamplers (0, 1, samplers);
        context->Draw (4, 0);

        ID3D11ShaderResourceView* clearViews[] { nullptr, nullptr };
        context->PSSetShaderResources (0, 2, clearViews);
        // The component is driven at 30 Hz on JUCE's message thread. Let
        // DXGI queue a normal v-synchronised present instead of refusing an
        // initial child-window frame with DXGI_ERROR_WAS_STILL_DRAWING. That
        // first refusal previously left a visible, black overlay despite a
        // valid camera mailbox. At this modest cadence the short present is
        // isolated from the camera and interval workers.
        const auto presentResult = swapChain->Present (1, 0);

        if (FAILED (presentResult))
        {
            handleRuntimeFailure ("GPU preview present", presentResult);
            return false;
        }

        return true;
    }

    void handleRuntimeFailure (const char* operation, const HRESULT result)
    {
        auto reason = hresultDetail (operation, result);
        // A renderer that cannot resize, create its planes, or present is no
        // longer a usable preview path even when DXGI does not classify the
        // HRESULT as a device-lost code. Mark it unavailable so Main removes
        // the opaque child overlay and lets the concurrent JPEG safety image
        // show instead of retaining a black rectangle.
        markDeviceUnavailable (std::move (reason));
    }

    void markDeviceUnavailable (juce::String reason)
    {
        hardwareAvailable = false;
        deviceLost = true;
        detail = std::move (reason);
        if (window != nullptr)
            ShowWindow (window, SW_HIDE);
    }

    void releaseD3D() noexcept
    {
        if (context != nullptr)
        {
            context->ClearState();
            context->Flush();
        }
        yView.Reset();
        uvView.Reset();
        yTexture.Reset();
        uvTexture.Reset();
        sampler.Reset();
        vertexBuffer.Reset();
        inputLayout.Reset();
        vertexShader.Reset();
        pixelShader.Reset();
        renderTarget.Reset();
        swapChain.Reset();
        context.Reset();
        device.Reset();
    }
};

NativeGpuCameraPreview::NativeGpuCameraPreview()
    : impl (std::make_unique<Impl> (*this))
{
    setInterceptsMouseClicks (false, false);
    setVisible (false);
}

NativeGpuCameraPreview::~NativeGpuCameraPreview()
{
    if (impl != nullptr)
    {
        impl->requestedVisible = false;
        impl->latestFrame.reset();
        impl->releaseD3D();
    }

    // HWNDComponent owns the HWND lifetime after setHWND(). Explicitly drop
    // it while the renderer pimpl still exists so WM_NCDESTROY cannot refer
    // to a stale renderer instance.
    setHWND (nullptr);
}

bool NativeGpuCameraPreview::initialise()
{
    if (impl == nullptr)
        return false;
    if (impl->hardwareAvailable)
        return true;

    impl->deviceLost = false;
    if (! impl->createWindow() || ! impl->initialiseD3D())
    {
        impl->releaseD3D();
        impl->hardwareAvailable = false;
        return false;
    }

    impl->hardwareAvailable = true;
    impl->detail = "Hardware D3D11 local preview available.";
    setPreviewVisible (false);
    return true;
}

bool NativeGpuCameraPreview::isHardwareAvailable() const noexcept
{
    return impl != nullptr && impl->hardwareAvailable && ! impl->deviceLost;
}

juce::String NativeGpuCameraPreview::getDetail() const
{
    return impl != nullptr ? impl->detail : "GPU preview renderer is unavailable.";
}

bool NativeGpuCameraPreview::submitFrame (
    std::shared_ptr<const video::MediaFoundationNv12PreviewFrame> frame)
{
    if (impl == nullptr || ! isHardwareAvailable())
        return false;

    if (! Impl::hasValidPackedNv12Frame (frame))
    {
        // A renderer must never leave the last live image on-screen when its
        // only available input is invalid. The engine validates too, but this
        // keeps the native overlay's failure mode self-contained.
        clearFrame();
        return false;
    }

    // MainComponent calls this from JUCE's message thread. Replacing the
    // pointer avoids a queue and bounds renderer latency to the newest frame.
    impl->latestFrame = std::move (frame);
    if (impl->window != nullptr && impl->requestedVisible)
    {
        // Rendering directly from Main's message-thread timer avoids relying
        // on a future WM_PAINT for the first frame of an HWNDComponent above
        // WebView2. WM_PAINT remains a harmless repaint path for resize or
        // exposure events.
        return impl->render();
    }

    return false;
}

void NativeGpuCameraPreview::clearFrame()
{
    if (impl == nullptr)
        return;

    impl->latestFrame.reset();
    impl->uploadedGeneration = 0;
    impl->requestedVisible = false;
    setVisible (false);
    if (impl->window != nullptr)
        ShowWindow (impl->window, SW_HIDE);
}

void NativeGpuCameraPreview::setPreviewVisible (bool shouldBeVisible)
{
    if (impl == nullptr)
        return;

    impl->requestedVisible = shouldBeVisible && isHardwareAvailable();
    setVisible (impl->requestedVisible);
    if (impl->window != nullptr)
    {
        ShowWindow (impl->window, impl->requestedVisible ? SW_SHOWNOACTIVATE : SW_HIDE);
        if (impl->requestedVisible)
        {
            SetWindowPos (impl->window, HWND_TOP, 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            InvalidateRect (impl->window, nullptr, FALSE);
        }
    }
}

} // namespace ninjam

#else

namespace ninjam
{

struct NativeGpuCameraPreview::Impl {};

NativeGpuCameraPreview::NativeGpuCameraPreview()
    : impl (std::make_unique<Impl>())
{
    setVisible (false);
}

NativeGpuCameraPreview::~NativeGpuCameraPreview() = default;

bool NativeGpuCameraPreview::initialise() { return false; }
bool NativeGpuCameraPreview::isHardwareAvailable() const noexcept { return false; }
juce::String NativeGpuCameraPreview::getDetail() const { return "GPU preview is only available on Windows."; }
bool NativeGpuCameraPreview::submitFrame (std::shared_ptr<const video::MediaFoundationNv12PreviewFrame>) { return false; }
void NativeGpuCameraPreview::clearFrame() {}
void NativeGpuCameraPreview::setPreviewVisible (bool) {}

} // namespace ninjam

#endif
