// MIT License
//
// Copyright (c) 2026 Michael Ledour
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "pch.h"

#include "helmet_overlay.h"
#include "helmet_graphics_binding.h"

#include <framework/dispatch.gen.h>
#include <log.h>

// stb_image gives us single-header PNG decoding with no extra build system
// plumbing. STBI_ONLY_PNG strips JPEG / BMP / TGA / GIF / HDR / etc. so we
// do not pay for code we never run. STB_IMAGE_IMPLEMENTATION is defined
// in exactly one TU (this one); if the overlay is ever split into more
// source files, the IMPLEMENTATION define must move to a dedicated
// stb_image.cpp to avoid multiple-definition errors.
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#pragma warning(push)
#pragma warning(disable : 4244 4456 4457 4459) // stb_image internals
#include <stb_image.h>
#pragma warning(pop)

#include <vector>

// D3D11 helmet-interior overlay.
//
// Renders the user's helmet PNG as a head-locked
// XrCompositionLayerQuad. distance_m is the plane distance from the
// eye; horizontal_fov_deg is the quad's apparent horizontal FOV in
// degrees (physical width = 2 × distance × tan(fov/2)); height
// follows the PNG aspect ratio so the image is never stretched.
//
// The swapchain is created with XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT
// — content is uploaded once at session start (acquire / wait /
// CopyResource(staging→swapchain) / release, then we drop the
// staging texture). The runtime composites that single image every
// frame on its own; appendLayer() just hands back the cached layer
// pointer with no per-frame texture work, which is the entire point
// of the static-image flag.
//
// Earlier revisions tried a XrCompositionLayerCylinderKHR backend
// for natural edge curvature, but neither runtime we test
// against (Pimax OpenXR official, PimaxXR) grants the extension.
// The kept-simple answer is to pre-warp the PNG offline with
// tools/cylinder_warp.py — the atan-based 1-D horizontal warp
// reconstructs the cylinder projection in the asset itself, the
// DLL stays a flat quad, and the result works on every runtime.
//
// The PNG is mandatory: if no PNG is found at
// helmetsDir / config.imageRelativePath, the overlay does not arm.
// Decoded once via stb_image at session init, optionally darkened by
// config.brightness, then uploaded to a staging texture. Per-frame
// work is one CopyResource of that staging into the acquired
// swapchain image; final alpha blending happens in the OpenXR
// compositor via XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT.
//
// A spherical XR_KHR_composition_layer_equirect2 path was prototyped
// and removed because Pimax OpenXR does not expose that extension.
// Bringing it back later is just a matter of restoring the implicit
// extension request and a tryInitEquirect2() that reuses the PNG.
//
// The session's graphics binding must be D3D11 OR D3D12. On D3D12
// hosts (MSFS, newer Forza, etc.) we bridge through D3D11On12 so the
// rest of this file stays written in plain D3D11 — the wrapper is
// created at session init and used only for the one-shot
// CopyResource into the static-image swapchain, so the per-frame
// hot path remains exactly zero work on either backend. Other
// bindings (Vulkan, OpenGL) bypass silently (see CLAUDE.md — never
// crash the host).
//
// D3D11 + D3D12 entry points are delay-loaded at link time so a
// Vulkan-only game that never enables the overlay never pulls
// d3d11.dll / d3d12.dll into its process. D3D11On12CreateDevice
// itself lives in d3d11.dll, so the D3D12-host path needs no
// additional DLL beyond what the native D3D11 path already pulls.

namespace openxr_api_layer {

    using namespace log;

    namespace {

        // DXGI format constants. Avoid pulling <dxgiformat.h> just for
        // these two values — the underlying types are stable.
        //   - 28: DXGI_FORMAT_R8G8B8A8_UNORM       (linear interpretation)
        //   - 29: DXGI_FORMAT_R8G8B8A8_UNORM_SRGB  (sRGB-decoded on sample)
        //
        // We prefer SRGB because PNG photo content is stored in sRGB
        // space, and the OpenXR compositor blends in linear space. Using
        // UNORM would skip the sRGB decode and the compositor would
        // treat midtones / highlights as already-linear, blowing them
        // out. Fallback to UNORM is kept for runtimes that don't expose
        // SRGB (rare, but possible).
        constexpr int64_t kFormatSRGB  = 29;
        constexpr int64_t kFormatUNORM = 28;

        const void* findInNextChain(const void* head, XrStructureType targetType) {
            const auto* current = reinterpret_cast<const XrBaseInStructure*>(head);
            while (current) {
                if (current->type == targetType) return current;
                current = current->next;
            }
            return nullptr;
        }

        // True iff a swapchain format list contains our preferred format.
        bool listHasFormat(const std::vector<int64_t>& formats, int64_t wanted) {
            for (auto f : formats) if (f == wanted) return true;
            return false;
        }

    } // namespace

    enum class HelmetOverlayMode {
        Disabled,
        Quad,
        StereoProjection,
    };

    struct HelmetOverlay::Impl {
        HelmetOverlayMode mode = HelmetOverlayMode::Disabled;
        HelmetOverlayConfig config;
        fancy::OpaqueTiles opaqueTiles;
        // Retain the decoded PNG only until session initialization consumes it.
        std::unique_ptr<uint8_t,decltype(&stbi_image_free)> preparedPixels{nullptr,&stbi_image_free};
        std::filesystem::path preparedPath;
        int preparedWidth=0,preparedHeight=0;
        fancy::OpaqueTiles preparedTiles;

        OpenXrApi* api = nullptr;
        XrSession session = XR_NULL_HANDLE;
        // Static-image swapchain — written once in createSwapchainFromPng,
        // composited every frame by the runtime without our help. Only
        // the handle is kept alive for the session lifetime; the
        // staging texture and the swapchain image pointer are released
        // at the end of the init function.
        XrSwapchain swapchain = XR_NULL_HANDLE;       // mono or LEFT
        XrSwapchain rightSwapchain = XR_NULL_HANDLE;  // RIGHT in stereo mode
        XrSpace viewSpace = XR_NULL_HANDLE;

        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        // D3D11on12 bridge — populated only when the host session is
        // bound to D3D12 (MSFS, newer Forza, etc.). Lets us keep the
        // entire texture-upload path written in plain D3D11 above this
        // line, while wrapping the runtime's D3D12 swapchain images
        // through CreateWrappedResource() at upload time. Null on
        // native D3D11 hosts. Held by the Impl so AcquireWrappedResources
        // / ReleaseWrappedResources see the same instance that
        // D3D11On12CreateDevice produced.
        ComPtr<ID3D11On12Device> d3d11on12;
        bool isD3D12Host = false;

        // Composition objects stay stable through xrEndFrame.
        // Mono mode uses quadLayer. Stereo mode uses one projection layer
        // with two ordered projection views (view 0 = left, view 1 = right).
        XrCompositionLayerQuad quadLayer{};
        XrCompositionLayerProjection projectionLayer{};
        XrCompositionLayerProjectionView projectionViews[2]{};
        bool stereoActive = false;
        bool projectionViewsValid = false;
        int stereoPngWidth = 0;
        int stereoPngHeight = 0;

        // PNG aspect ratio captured at init so live-edit can recompute
        // the quad height when the user changes horizontal_fov_deg or
        // distance_m, without re-decoding the PNG.
        float pngAspectRatio = 1.0f;  // height / width

        // DXGI format selected at init, used for both the (transient)
        // staging texture and the XR swapchain. SRGB when the runtime
        // exposes it, UNORM otherwise. Storing it on Impl avoids
        // re-querying the format list during the init helpers.
        int64_t swapchainFormat = kFormatUNORM;
        DXGI_FORMAT d3dFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    };

    HelmetOverlay::HelmetOverlay() : m_impl(std::make_unique<Impl>()) {}
    HelmetOverlay::~HelmetOverlay() { shutdown(); }

    // --- initialize() decomposed into helpers. --------------------------

    namespace {

        // Loads a PNG at `path` into a newly-allocated RGBA8 buffer.
        // Returns true on success, in which case caller takes ownership
        // of `*outPixels` and must eventually free it with stbi_image_free.
        // On failure nothing is allocated and an error is logged.
        bool loadPngRgba8(const std::filesystem::path& path,
                          uint8_t** outPixels,
                          int* outWidth,
                          int* outHeight) {
            int channels = 0;
            // stbi_load returns RGBA when the 4th arg is 4, regardless
            // of the source channel count. stb_image opens files via
            // fopen under the hood; Windows-specific path issues are
            // handled by stb_image's internal wide-char path on _WIN32.
            *outPixels = stbi_load(path.string().c_str(), outWidth, outHeight, &channels, 4);
            if (!*outPixels) {
                const char* reason = stbi_failure_reason();
                Log(fmt::format("HelmetOverlay: stbi_load('{}') failed: {}\n",
                                path.string(), reason ? reason : "unknown"));
                return false;
            }
            return true;
        }

        void normalizeAutoAlpha(uint8_t* rgba,int w,int h) {
            const auto changed=fancy::normalizeNearOpaque(rgba,w,h);
            if(changed)Log(fmt::format("AUTO CROP: normalized {} near-opaque texels (alpha 248..254)\n",changed));
        }

    } // namespace

    bool HelmetOverlay::prepareAutoCropPng(const HelmetOverlayConfig& config,
                                          const std::vector<std::filesystem::path>& searchDirs,
                                          fancy::Rect& aperture,fancy::Quad& quad) {
        m_impl->preparedPixels.reset();m_impl->preparedTiles.reset();m_impl->preparedPath.clear();
        for(const auto& dir:searchDirs){
            std::error_code ec;auto path=dir/config.imageRelativePath;
            if(std::filesystem::exists(path,ec)){m_impl->preparedPath=path;break;}
        }
        if(m_impl->preparedPath.empty()||!config.enabled||config.stereoEnabled)return false;
        uint8_t* pixels=nullptr;
        int w=0,h=0;
        if(!loadPngRgba8(m_impl->preparedPath,&pixels,&w,&h))return false;
        m_impl->preparedPixels.reset(pixels);
        m_impl->preparedWidth=w;m_impl->preparedHeight=h;
        normalizeAutoAlpha(pixels,w,h);
        if(!m_impl->preparedTiles.build(pixels,w,h)||!m_impl->preparedTiles.aperture(aperture))return false;
        Log(fmt::format("AUTO CROP aperture UV: left={:.4f}, right={:.4f}, top={:.4f}, bottom={:.4f}\n",
                        aperture.l,aperture.r,aperture.b,aperture.t));
        constexpr float pi=3.14159265358979323846f;
        float halfFov=config.horizontal_fov_deg*.5f*pi/180.f;
        float width=2.f*config.distance_m*std::tan(halfFov);
        float height=width*(float(h)/float(w));
        float y=config.distance_m*std::tan(config.vertical_offset_deg*pi/180.f);
        quad={0,y,-config.distance_m,width,height};
        return std::isfinite(width)&&std::isfinite(height)&&width>0&&height>0;
    }

    bool HelmetOverlay::initialize(OpenXrApi* api,
                                   XrSession session,
                                   const void* sessionCreateInfoNextChain,
                                   const HelmetOverlayConfig& config,
                                   const std::vector<std::filesystem::path>& helmetsSearchDirs) {
        m_impl->opaqueTiles.reset();
        m_impl->config = config;
        m_impl->api = api;
        m_impl->session = session;

        if (!config.enabled) {
            Log("HelmetOverlay: disabled by config, staying inert\n");
            return false;
        }
        if (!api) {
            ErrorLog("HelmetOverlay: OpenXrApi* is null, cannot arm\n");
            return false;
        }

        // ---- Locate the app's graphics binding. -----------------------
        // Detection priority is in detectGraphicsBindingType() (see
        // helmet_graphics_binding.h, unit-tested in
        // test_helmet_graphics_binding.cpp). The switch below is just
        // the wiring: turn the detected type into a usable
        // ID3D11Device + ID3D11DeviceContext, either native (D3D11
        // host) or via D3D11On12 bridge (D3D12 host). Vulkan / OpenGL
        // hosts return None and the overlay degrades to bypass per
        // best-practices rule 9 — never crash the host.
        switch (detectGraphicsBindingType(sessionCreateInfoNextChain)) {
        case GraphicsBindingType::D3D11: {
            const auto* d3d11Binding = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(
                findInNextChain(sessionCreateInfoNextChain, XR_TYPE_GRAPHICS_BINDING_D3D11_KHR));
            if (!d3d11Binding || !d3d11Binding->device) {
                Log("HelmetOverlay: D3D11 binding had null device, overlay will not arm\n");
                return false;
            }
            m_impl->isD3D12Host = false;
            m_impl->device = d3d11Binding->device;
            m_impl->device->GetImmediateContext(&m_impl->context);
            if (!m_impl->context) {
                ErrorLog("HelmetOverlay: ID3D11Device had no immediate context\n");
                return false;
            }
            Log("HelmetOverlay: native D3D11 host detected\n");
            break;
        }
        case GraphicsBindingType::D3D12: {
            const auto* d3d12Binding = reinterpret_cast<const XrGraphicsBindingD3D12KHR*>(
                findInNextChain(sessionCreateInfoNextChain, XR_TYPE_GRAPHICS_BINDING_D3D12_KHR));
            if (!d3d12Binding || !d3d12Binding->device || !d3d12Binding->queue) {
                Log("HelmetOverlay: D3D12 binding had null device or queue, overlay will not arm\n");
                return false;
            }
            // D3D11On12CreateDevice lives in d3d11.dll; the layer DLL
            // delay-loads d3d11.dll, so this is the moment that DLL is
            // actually mapped into the host process — exactly like the
            // native D3D11 path on the previous branch.
            //
            // Passing nullptr for pFeatureLevels + 0 for FeatureLevels
            // lets D3D11on12 inherit the D3D12 device's feature level,
            // which is always at least 11_0 (D3D12 minimum). The single-
            // queue path is what every D3D12 game uses.
            ID3D12CommandQueue* queues[] = { d3d12Binding->queue };
            const HRESULT hr = D3D11On12CreateDevice(
                d3d12Binding->device,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                /*pFeatureLevels=*/ nullptr,
                /*FeatureLevels=*/ 0,
                reinterpret_cast<IUnknown* const*>(queues),
                /*NumQueues=*/ 1,
                /*NodeMask=*/ 0,
                m_impl->device.GetAddressOf(),
                m_impl->context.GetAddressOf(),
                /*pChosenFeatureLevel=*/ nullptr);
            if (FAILED(hr) || !m_impl->device || !m_impl->context) {
                Log(fmt::format("HelmetOverlay: D3D11On12CreateDevice failed, hr=0x{:08X} — overlay will not arm\n",
                                static_cast<uint32_t>(hr)));
                return false;
            }
            // QueryInterface for the ID3D11On12Device facet so
            // createSwapchainFromPng() can later CreateWrappedResource
            // around the runtime's D3D12 swapchain images.
            if (FAILED(m_impl->device.As(&m_impl->d3d11on12)) || !m_impl->d3d11on12) {
                Log("HelmetOverlay: ID3D11On12Device QueryInterface failed — overlay will not arm\n");
                return false;
            }
            m_impl->isD3D12Host = true;
            Log("HelmetOverlay: D3D12 host detected, using D3D11On12 bridge\n");
            break;
        }
        case GraphicsBindingType::None:
        default:
            Log("HelmetOverlay: session is neither D3D11 nor D3D12 (Vulkan / OpenGL host), "
                "overlay will not run\n");
            return false;
        }

        // ---- Common: format support check. ----------------------------
        uint32_t formatCount = 0;
        if (XR_FAILED(api->xrEnumerateSwapchainFormats(session, 0, &formatCount, nullptr)) ||
            formatCount == 0) {
            Log("HelmetOverlay: xrEnumerateSwapchainFormats returned 0 formats\n");
            return false;
        }
        std::vector<int64_t> formats(formatCount);
        if (XR_FAILED(api->xrEnumerateSwapchainFormats(session, formatCount, &formatCount, formats.data()))) {
            Log("HelmetOverlay: xrEnumerateSwapchainFormats failed on second call\n");
            return false;
        }

        // Prefer SRGB so PNG sRGB content gamma-decodes correctly in the
        // compositor. UNORM is the fallback for runtimes that only
        // expose linear formats.
        if (listHasFormat(formats, kFormatSRGB)) {
            m_impl->swapchainFormat = kFormatSRGB;
            m_impl->d3dFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            Log("HelmetOverlay: using R8G8B8A8_UNORM_SRGB swapchain (correct gamma for PNG content)\n");
        } else if (listHasFormat(formats, kFormatUNORM)) {
            m_impl->swapchainFormat = kFormatUNORM;
            m_impl->d3dFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            Log("HelmetOverlay: SRGB unavailable, falling back to R8G8B8A8_UNORM "
                "(PNG photo content may appear slightly over-bright)\n");
        } else {
            Log("HelmetOverlay: runtime exposes neither RGBA8 UNORM nor SRGB, bypassing\n");
            return false;
        }

        // ---- Common: head-locked reference space. ---------------------
        XrReferenceSpaceCreateInfo rci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        rci.poseInReferenceSpace.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        rci.poseInReferenceSpace.position = {0.0f, 0.0f, 0.0f};
        if (XR_FAILED(api->xrCreateReferenceSpace(session, &rci, &m_impl->viewSpace))) {
            Log("HelmetOverlay: xrCreateReferenceSpace(VIEW) failed\n");
            return false;
        }

        // ---- Locate + load helmet PNG(s). ---------------------------
        // Mono mode preserves the original single-image behaviour.
        // Stereo mode resolves and uploads two same-sized PNGs and assigns
        // them to the ordered left/right views of one projection layer.
        const auto resolvePng = [&](const std::string& relativePath) -> std::filesystem::path {
            for (const auto& dir : helmetsSearchDirs) {
                std::error_code ec;
                const std::filesystem::path candidate = dir / relativePath;
                if (std::filesystem::exists(candidate, ec)) return candidate;
            }
            return {};
        };

        const auto describeSearch = [&](const std::string& relativePath) {
            std::string searched;
            for (const auto& dir : helmetsSearchDirs) {
                if (!searched.empty()) searched += ", ";
                searched += (dir / relativePath).string();
            }
            return searched.empty() ? std::string("<no search dirs>") : searched;
        };

        struct PixelGuard {
            uint8_t* p = nullptr;
            ~PixelGuard() { if (p) stbi_image_free(p); }
        };

        m_impl->stereoActive = false;

        if (config.stereoEnabled) {
            const auto leftPath = resolvePng(config.leftImageRelativePath);
            const auto rightPath = resolvePng(config.rightImageRelativePath);
            if (leftPath.empty() || rightPath.empty()) {
                if (leftPath.empty()) {
                    ErrorLog(fmt::format(
                        "HelmetOverlay: stereo LEFT PNG '{}' not found (searched: {})\n",
                        config.leftImageRelativePath, describeSearch(config.leftImageRelativePath)));
                }
                if (rightPath.empty()) {
                    ErrorLog(fmt::format(
                        "HelmetOverlay: stereo RIGHT PNG '{}' not found (searched: {})\n",
                        config.rightImageRelativePath, describeSearch(config.rightImageRelativePath)));
                }
                return false;
            }

            Log(fmt::format("HelmetOverlay: stereo LEFT PNG {}\n", leftPath.string()));
            Log(fmt::format("HelmetOverlay: stereo RIGHT PNG {}\n", rightPath.string()));

            PixelGuard leftPixels;
            PixelGuard rightPixels;
            int leftW = 0, leftH = 0, rightW = 0, rightH = 0;
            if (!loadPngRgba8(leftPath, &leftPixels.p, &leftW, &leftH) ||
                !loadPngRgba8(rightPath, &rightPixels.p, &rightW, &rightH)) {
                return false;
            }

            if (leftW != rightW || leftH != rightH) {
                ErrorLog(fmt::format(
                    "HelmetOverlay: stereo PNG dimensions differ (L={}x{}, R={}x{}); "
                    "both images must match exactly\n",
                    leftW, leftH, rightW, rightH));
                return false;
            }

            m_impl->pngAspectRatio =
                static_cast<float>(leftH) / static_cast<float>(leftW);

            if (!createSwapchainFromPng(leftPixels.p, leftW, leftH, &m_impl->swapchain) ||
                !createSwapchainFromPng(rightPixels.p, rightW, rightH, &m_impl->rightSwapchain) ||
                !tryInitStereoProjection(leftW, leftH)) {
                Log("HelmetOverlay: stereo projection init failed, staying inert\n");
                return false;
            }

            m_impl->stereoActive = true;
            m_impl->mode = HelmetOverlayMode::StereoProjection;
            Log(fmt::format(
                "HelmetOverlay: armed STEREO PROJECTION. fov={:.0f} deg, "
                "v_offset={:+.1f} deg, left='{}', right='{}'\n",
                config.horizontal_fov_deg,
                config.vertical_offset_deg,
                config.leftImageRelativePath,
                config.rightImageRelativePath));
            return true;
        }

        const auto pngPath = resolvePng(config.imageRelativePath);
        if (pngPath.empty()) {
            ErrorLog(fmt::format("HelmetOverlay: PNG '{}' not found (searched: {}), "
                                 "overlay will not arm\n",
                                 config.imageRelativePath,
                                 describeSearch(config.imageRelativePath)));
            return false;
        }
        Log(fmt::format("HelmetOverlay: using PNG {}\n", pngPath.string()));

        PixelGuard pngPixels;
        int pngW = 0, pngH = 0;
        if(m_impl->preparedPixels&&m_impl->preparedPath==pngPath) {
            pngPixels.p=m_impl->preparedPixels.release();
            pngW=m_impl->preparedWidth;pngH=m_impl->preparedHeight;
            m_impl->opaqueTiles=std::move(m_impl->preparedTiles);
        } else if (!loadPngRgba8(pngPath, &pngPixels.p, &pngW, &pngH)) {
            return false;
        }
        m_impl->preparedPixels.reset();m_impl->preparedTiles.reset();m_impl->preparedPath.clear();

        m_impl->pngAspectRatio =
            static_cast<float>(pngH) / static_cast<float>(pngW);

        // Reuse the decoded PNG to obtain alpha coverage with no second decode.
        if (config.captureAlphaForFancyCrop && !m_impl->opaqueTiles.ready()) {
            try {
                normalizeAutoAlpha(pngPixels.p,pngW,pngH);
                if (!m_impl->opaqueTiles.build(pngPixels.p,pngW,pngH))
                    Log("Fancy Crop: alpha coverage unavailable; using normal crop\n");
            } catch (...) {
                m_impl->opaqueTiles.reset();
                Log("Fancy Crop: alpha coverage allocation failed; using normal crop\n");
            }
        }
        if (!createSwapchainFromPng(pngPixels.p, pngW, pngH, &m_impl->swapchain) ||
            !tryInitQuad(m_impl->swapchain, pngW, pngH,
                         XR_EYE_VISIBILITY_BOTH, &m_impl->quadLayer)) {
            Log("HelmetOverlay: quad init failed, staying inert\n");
            return false;
        }

        m_impl->mode = HelmetOverlayMode::Quad;
        Log(fmt::format("HelmetOverlay: armed. distance={:.2f}m, size={:.2f}x{:.2f}m\n",
                        config.distance_m,
                        m_impl->quadLayer.size.width,
                        m_impl->quadLayer.size.height));
        return true;
    }

    // --- Quad init. The PNG is mandatory: swapchain + staging are
    // sized to it, and the quad height in meters is derived from the
    // PNG aspect ratio so the image is never stretched — the user
    // controls horizontal_fov_deg + distance_m, both width and height
    // follow automatically.

    // Shared swapchain + staging-texture setup used by both backends.
    // Creates the XrSwapchain (single static image — see
    // XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) at PNG dimensions and
    // uploads the PNG bytes (with brightness multiplier applied) into
    // it ONCE. After this, the runtime composites that one image every
    // frame on its own — the layer never touches the swapchain again,
    // so the per-frame hot path drops the acquire/wait/copy/release
    // dance entirely. Both staging and the swapchain image pointer
    // are released at the end of the function; only the XrSwapchain
    // handle survives, used by m_impl->quadLayer.subImage.swapchain.
    bool HelmetOverlay::createSwapchainFromPng(uint8_t* pngPixels,
                                               int pngWidth,
                                               int pngHeight,
                                               XrSwapchain* outSwapchain) {
        if (!pngPixels || pngWidth <= 0 || pngHeight <= 0 || !outSwapchain) {
            Log("HelmetOverlay: createSwapchainFromPng called with invalid arguments\n");
            return false;
        }
        *outSwapchain = XR_NULL_HANDLE;

        const uint32_t texW = static_cast<uint32_t>(pngWidth);
        const uint32_t texH = static_cast<uint32_t>(pngHeight);
        XrSwapchain swapchain = XR_NULL_HANDLE;

        const auto fail = [&](const std::string& message) {
            Log(message);
            if (swapchain != XR_NULL_HANDLE) {
                m_impl->api->xrDestroySwapchain(swapchain);
                swapchain = XR_NULL_HANDLE;
            }
            return false;
        };

        XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sci.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
        sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                         XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        sci.format = m_impl->swapchainFormat;
        sci.sampleCount = 1;
        sci.width = texW;
        sci.height = texH;
        sci.faceCount = 1;
        sci.arraySize = 1;
        sci.mipCount = 1;
        if (XR_FAILED(m_impl->api->xrCreateSwapchain(
                m_impl->session, &sci, &swapchain))) {
            return fail("HelmetOverlay: xrCreateSwapchain failed\n");
        }

        uint32_t imageCount = 0;
        if (XR_FAILED(m_impl->api->xrEnumerateSwapchainImages(
                swapchain, 0, &imageCount, nullptr)) || imageCount == 0) {
            return fail("HelmetOverlay: xrEnumerateSwapchainImages returned 0\n");
        }

        ID3D11Texture2D* swapchainImage = nullptr;
        ComPtr<ID3D11Texture2D> wrappedSwapchainImage;

        if (!m_impl->isD3D12Host) {
            std::vector<XrSwapchainImageD3D11KHR> images(
                imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
            if (XR_FAILED(m_impl->api->xrEnumerateSwapchainImages(
                    swapchain, imageCount, &imageCount,
                    reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())))) {
                return fail("HelmetOverlay: xrEnumerateSwapchainImages (D3D11) failed\n");
            }
            swapchainImage = images[0].texture;
        } else {
            std::vector<XrSwapchainImageD3D12KHR> images(
                imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
            if (XR_FAILED(m_impl->api->xrEnumerateSwapchainImages(
                    swapchain, imageCount, &imageCount,
                    reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())))) {
                return fail("HelmetOverlay: xrEnumerateSwapchainImages (D3D12) failed\n");
            }

            D3D11_RESOURCE_FLAGS flags11{};
            flags11.BindFlags = D3D11_BIND_RENDER_TARGET;
            const HRESULT hr = m_impl->d3d11on12->CreateWrappedResource(
                images[0].texture,
                &flags11,
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                IID_PPV_ARGS(wrappedSwapchainImage.GetAddressOf()));
            if (FAILED(hr) || !wrappedSwapchainImage) {
                return fail(fmt::format(
                    "HelmetOverlay: ID3D11On12Device::CreateWrappedResource failed, "
                    "hr=0x{:08X}\n", static_cast<uint32_t>(hr)));
            }
            swapchainImage = wrappedSwapchainImage.Get();
        }

        // The caller owns a freshly decoded mutable PNG. Premultiply in
        // place, avoiding a second full-size CPU buffer and memcpy.
        const size_t pixelBytes = static_cast<size_t>(texW) * texH * 4u;
        const float bright = m_impl->config.brightness;
        for (size_t i = 0; i + 3 < pixelBytes; i += 4) {
            if (bright == 1.0f && pngPixels[i + 3] == 255) continue;
            const float a = pngPixels[i + 3] / 255.0f;
            const float scale = a * bright;
            pngPixels[i + 0] = static_cast<uint8_t>(pngPixels[i + 0] * scale);
            pngPixels[i + 1] = static_cast<uint8_t>(pngPixels[i + 1] * scale);
            pngPixels[i + 2] = static_cast<uint8_t>(pngPixels[i + 2] * scale);
        }
        Log(fmt::format(
            "HelmetOverlay: premultiplied alpha + brightness={:.2f} into texture\n",
            bright));

        D3D11_TEXTURE2D_DESC td{};
        td.Width = texW;
        td.Height = texH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = m_impl->d3dFormat;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = pngPixels;
        sd.SysMemPitch = texW * 4u;

        ComPtr<ID3D11Texture2D> staging;
        const HRESULT hr = m_impl->device->CreateTexture2D(&td, &sd, &staging);
        if (FAILED(hr)) {
            return fail(fmt::format(
                "HelmetOverlay: CreateTexture2D(staging) failed, hr=0x{:08X}\n",
                static_cast<uint32_t>(hr)));
        }

        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        uint32_t imageIndex = 0;
        if (XR_FAILED(m_impl->api->xrAcquireSwapchainImage(
                swapchain, &ai, &imageIndex))) {
            return fail("HelmetOverlay: one-shot xrAcquireSwapchainImage failed\n");
        }

        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(m_impl->api->xrWaitSwapchainImage(swapchain, &wi))) {
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            m_impl->api->xrReleaseSwapchainImage(swapchain, &ri);
            return fail("HelmetOverlay: one-shot xrWaitSwapchainImage failed\n");
        }

        if (m_impl->isD3D12Host) {
            ID3D11Resource* wrapped[] = { swapchainImage };
            m_impl->d3d11on12->AcquireWrappedResources(wrapped, 1);
            m_impl->context->CopyResource(swapchainImage, staging.Get());
            m_impl->d3d11on12->ReleaseWrappedResources(wrapped, 1);
            m_impl->context->Flush();
        } else {
            m_impl->context->CopyResource(swapchainImage, staging.Get());
        }

        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (XR_FAILED(m_impl->api->xrReleaseSwapchainImage(swapchain, &ri))) {
            return fail("HelmetOverlay: one-shot xrReleaseSwapchainImage failed\n");
        }

        *outSwapchain = swapchain;
        return true;
    }

    // --- Quad backend. Flat plane head-locked at distance_m. -----------
    // Physical quad width is derived from the angular FOV the user
    // wants and the distance: quadW = 2 * distance_m * tan(fov/2).
    // That decouples coverage (set by horizontal_fov_deg) from depth
    // feel (set by distance_m).
    bool HelmetOverlay::tryInitQuad(XrSwapchain swapchain,
                                      int pngWidth,
                                      int pngHeight,
                                      XrEyeVisibility eyeVisibility,
                                      XrCompositionLayerQuad* outLayer) {
        if (swapchain == XR_NULL_HANDLE || !outLayer ||
            pngWidth <= 0 || pngHeight <= 0) {
            return false;
        }

        constexpr float kPi = 3.14159265358979323846f;
        const float halfFov =
            m_impl->config.horizontal_fov_deg * 0.5f * kPi / 180.0f;
        const float quadW =
            2.0f * m_impl->config.distance_m * std::tan(halfFov);
        const float aspect =
            static_cast<float>(pngHeight) / static_cast<float>(pngWidth);
        const float quadH = quadW * aspect;

        *outLayer = {};
        outLayer->type = XR_TYPE_COMPOSITION_LAYER_QUAD;
        outLayer->next = nullptr;
        outLayer->layerFlags =
            XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        outLayer->space = m_impl->viewSpace;
        outLayer->eyeVisibility = eyeVisibility;
        outLayer->subImage.swapchain = swapchain;
        outLayer->subImage.imageRect.offset = {0, 0};
        outLayer->subImage.imageRect.extent = {pngWidth, pngHeight};
        outLayer->subImage.imageArrayIndex = 0;

        const float vOffsetY =
            m_impl->config.distance_m *
            std::tan(m_impl->config.vertical_offset_deg * kPi / 180.0f);

        outLayer->pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        outLayer->pose.position = {0.0f, vOffsetY, -m_impl->config.distance_m};
        outLayer->size = {quadW, quadH};
        return true;
    }

    // --- Stereo projection backend. ------------------------------------
    // One projection layer contains exactly two ordered views. The runtime
    // therefore routes view[0] to the left display and view[1] to the right
    // display as part of normal stereo projection composition, without
    // depending on XrCompositionLayerQuad::eyeVisibility.
    bool HelmetOverlay::tryInitStereoProjection(int pngWidth, int pngHeight) {
        if (m_impl->swapchain == XR_NULL_HANDLE ||
            m_impl->rightSwapchain == XR_NULL_HANDLE ||
            pngWidth <= 0 || pngHeight <= 0) {
            return false;
        }

        m_impl->stereoPngWidth = pngWidth;
        m_impl->stereoPngHeight = pngHeight;
        m_impl->projectionViewsValid = false;

        m_impl->projectionLayer = {};
        m_impl->projectionLayer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
        m_impl->projectionLayer.next = nullptr;
        m_impl->projectionLayer.layerFlags =
            XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        m_impl->projectionLayer.space = m_impl->viewSpace;
        m_impl->projectionLayer.viewCount = 2;
        m_impl->projectionLayer.views = m_impl->projectionViews;

        for (uint32_t i = 0; i < 2; ++i) {
            auto& pv = m_impl->projectionViews[i];
            pv = {};
            pv.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            pv.next = nullptr;
            pv.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
            pv.pose.position = {0.0f, 0.0f, 0.0f};
            pv.subImage.swapchain =
                (i == 0) ? m_impl->swapchain : m_impl->rightSwapchain;
            pv.subImage.imageRect.offset = {0, 0};
            pv.subImage.imageRect.extent = {pngWidth, pngHeight};
            pv.subImage.imageArrayIndex = 0;
        }

        updateStereoProjectionFov();
        return true;
    }

    void HelmetOverlay::updateStereoProjectionFov() {
        if (!m_impl || m_impl->stereoPngWidth <= 0 ||
            m_impl->stereoPngHeight <= 0) {
            return;
        }

        constexpr float kPi = 3.14159265358979323846f;
        const float halfH =
            m_impl->config.horizontal_fov_deg * 0.5f * kPi / 180.0f;
        const float tanHalfH = std::tan(halfH);
        const float aspect =
            static_cast<float>(m_impl->stereoPngHeight) /
            static_cast<float>(m_impl->stereoPngWidth);
        const float halfVTan = tanHalfH * aspect;
        const float centerVTan =
            std::tan(m_impl->config.vertical_offset_deg * kPi / 180.0f);

        XrFovf fov{};
        fov.angleLeft = -halfH;
        fov.angleRight = halfH;
        fov.angleUp = std::atan(centerVTan + halfVTan);
        fov.angleDown = std::atan(centerVTan - halfVTan);

        m_impl->projectionViews[0].fov = fov;
        m_impl->projectionViews[1].fov = fov;
    }

    bool HelmetOverlay::updateStereoProjectionViews(
        const XrView* views, uint32_t viewCount) {
        if (!m_impl ||
            m_impl->mode != HelmetOverlayMode::StereoProjection ||
            !views || viewCount != 2) {
            return false;
        }

        m_impl->projectionViews[0].pose = views[0].pose;
        m_impl->projectionViews[1].pose = views[1].pose;
        updateStereoProjectionFov();
        m_impl->projectionViewsValid = true;
        return true;
    }

    bool HelmetOverlay::usesStereoProjection() const {
        return m_impl &&
               m_impl->mode == HelmetOverlayMode::StereoProjection;
    }

    XrSpace HelmetOverlay::getViewSpace() const {
        return m_impl ? m_impl->viewSpace : XR_NULL_HANDLE;
    }

    // --- Per-frame entry point. -----------------------------------------

    uint32_t HelmetOverlay::appendLayers(
        XrTime /*displayTime*/,
        const XrCompositionLayerBaseHeader** outLayers,
        uint32_t capacity) {
        if (!m_impl || !outLayers || capacity == 0) return 0;
        if (m_impl->mode == HelmetOverlayMode::Disabled) return 0;

        if (m_impl->mode == HelmetOverlayMode::StereoProjection) {
            if (!m_impl->projectionViewsValid ||
                m_impl->swapchain == XR_NULL_HANDLE ||
                m_impl->rightSwapchain == XR_NULL_HANDLE) {
                return 0;
            }
            outLayers[0] =
                reinterpret_cast<const XrCompositionLayerBaseHeader*>(
                    &m_impl->projectionLayer);
            return 1;
        }

        if (m_impl->swapchain == XR_NULL_HANDLE) return 0;
        outLayers[0] =
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(
                &m_impl->quadLayer);
        return 1;
    }

    void HelmetOverlay::updateLiveTunables(
        const HelmetOverlayConfig& newConfig) {
        if (!m_impl || m_impl->mode == HelmetOverlayMode::Disabled) return;

        const bool sameDistance =
            std::abs(m_impl->config.distance_m - newConfig.distance_m) < 1e-4f;
        const bool sameFov =
            std::abs(m_impl->config.horizontal_fov_deg -
                     newConfig.horizontal_fov_deg) < 1e-3f;
        const bool sameVOffset =
            std::abs(m_impl->config.vertical_offset_deg -
                     newConfig.vertical_offset_deg) < 1e-3f;
        if (sameDistance && sameFov && sameVOffset) return;

        m_impl->config.distance_m = newConfig.distance_m;
        m_impl->config.horizontal_fov_deg = newConfig.horizontal_fov_deg;
        m_impl->config.vertical_offset_deg = newConfig.vertical_offset_deg;

        if (m_impl->mode == HelmetOverlayMode::StereoProjection) {
            updateStereoProjectionFov();
            Log(fmt::format(
                "HelmetOverlay: live-tuned STEREO PROJECTION fov={:.0f} deg, "
                "v_offset={:+.1f} deg (distance_m ignored in projection mode)\\n",
                newConfig.horizontal_fov_deg,
                newConfig.vertical_offset_deg));
            return;
        }

        constexpr float kPi = 3.14159265358979323846f;
        const float halfFov =
            newConfig.horizontal_fov_deg * 0.5f * kPi / 180.0f;
        const float quadW =
            2.0f * newConfig.distance_m * std::tan(halfFov);
        const float quadH = quadW * m_impl->pngAspectRatio;
        const float vOffsetY =
            newConfig.distance_m *
            std::tan(newConfig.vertical_offset_deg * kPi / 180.0f);

        m_impl->quadLayer.pose.position =
            {0.0f, vOffsetY, -newConfig.distance_m};
        m_impl->quadLayer.size = {quadW, quadH};

        Log(fmt::format(
            "HelmetOverlay: live-tuned distance={:.2f}m, fov={:.0f} deg, "
            "v_offset={:+.1f} deg, size={:.2f}x{:.2f}m\\n",
            newConfig.distance_m,
            newConfig.horizontal_fov_deg,
            newConfig.vertical_offset_deg,
            quadW,
            quadH));
    }

    void HelmetOverlay::shutdown() {
        if (!m_impl) return;
        m_impl->opaqueTiles.reset();
        if (m_impl->api) {
            if (m_impl->viewSpace != XR_NULL_HANDLE) {
                m_impl->api->xrDestroySpace(m_impl->viewSpace);
                m_impl->viewSpace = XR_NULL_HANDLE;
            }
            if (m_impl->rightSwapchain != XR_NULL_HANDLE) {
                m_impl->api->xrDestroySwapchain(m_impl->rightSwapchain);
                m_impl->rightSwapchain = XR_NULL_HANDLE;
            }
            if (m_impl->swapchain != XR_NULL_HANDLE) {
                m_impl->api->xrDestroySwapchain(m_impl->swapchain);
                m_impl->swapchain = XR_NULL_HANDLE;
            }
        }

        m_impl->d3d11on12.Reset();
        m_impl->context.Reset();
        m_impl->device.Reset();
        m_impl->isD3D12Host = false;
        m_impl->stereoActive = false;
        m_impl->projectionViewsValid = false;
        m_impl->stereoPngWidth = 0;
        m_impl->stereoPngHeight = 0;
        m_impl->session = XR_NULL_HANDLE;
        m_impl->api = nullptr;
        m_impl->mode = HelmetOverlayMode::Disabled;
    }

    const fancy::OpaqueTiles* HelmetOverlay::getOpaqueTiles() const {
        return m_impl && m_impl->mode == HelmetOverlayMode::Quad &&
               m_impl->opaqueTiles.ready() ? &m_impl->opaqueTiles : nullptr;
    }

    bool HelmetOverlay::isArmed() const {
        return m_impl && m_impl->mode != HelmetOverlayMode::Disabled;
    }

} // namespace openxr_api_layer

