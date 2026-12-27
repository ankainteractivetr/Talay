/*

MIT License

Copyright (c) 2025 AnkA Interactive

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/


#include "pch.h"
#include "OImagePresenter.hpp"

#include "framework/Core/Object/ObjectIdentity.hpp"
#include "framework/Graphics/Surface.hpp"
#include "framework/Graphics/Renderer/IRenderer.hpp"
#include "framework/Graphics/Renderer/ORenderer.hpp"
#include "framework/Graphics/Resource/IGraphicsResourceKeeper.hpp"
#include "framework/Graphics/Resource/OGraphicsResourceKeeper.hpp"
#include "framework/Graphics/Bitmap/ISurfaceBitmapFactory.hpp"
#include "framework/Graphics/Bitmap/OSurfaceBitmapFactory.hpp"
#include "framework/Graphics/Bitmap/ISurfaceBitmap.hpp"
#include "framework/Graphics/Image/ImageSequence.hpp"
#include "framework/Graphics/Image/DecodedImage.hpp"
#include "framework/Graphics/Effect/IPixelEffect.hpp"

#include <robuffer.h>
#include <winrt/Windows.Storage.Streams.h>
#include <d2d1.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

using namespace anka::GUI::Presentation;

using anka::Core::Object::ObjectIdentity;
using anka::Graphics::SurfaceId;
using anka::Graphics::k_invalidSurface;
using anka::Graphics::Renderer::IRenderer;
using anka::Graphics::Renderer::ORenderer;
using anka::Graphics::Resource::IGraphicsResourceKeeper;
using anka::Graphics::Resource::OGraphicsResourceKeeper;
using anka::Graphics::Bitmap::ISurfaceBitmap;
using anka::Graphics::Bitmap::ISurfaceBitmapFactory;
using anka::Graphics::Bitmap::OSurfaceBitmapFactory;
using anka::Graphics::Image::ImageSequence;
using anka::Graphics::Effect::IPixelEffect;

using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::Storage::Streams::IBuffer;
using winrt::Microsoft::UI::Xaml::DispatcherTimer;
using winrt::Microsoft::UI::Xaml::Controls::Image;
using winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap;

namespace
{
   // XAML's "Auto": clears an explicit Width/Height back to size-to-content.
   constexpr double k_autoSize {std::numeric_limits<double>::quiet_NaN()};

   class SurfaceLease final
   {
      public:

         SurfaceLease() = default;

         SurfaceLease(IGraphicsResourceKeeper& resources, SurfaceId surface) noexcept :
            m_resources {&resources},
            m_surface {surface}
         {}

         SurfaceLease(const SurfaceLease&) = delete;
         SurfaceLease& operator=(const SurfaceLease&) = delete;

         SurfaceLease(SurfaceLease&& other) noexcept :
            m_resources {std::exchange(other.m_resources, nullptr)},
            m_surface {std::exchange(other.m_surface, k_invalidSurface)}
         {}

         SurfaceLease& operator=(SurfaceLease&& other) noexcept
         {
            if (this != &other) {
               reset();
               m_resources = std::exchange(other.m_resources, nullptr);
               m_surface = std::exchange(other.m_surface, k_invalidSurface);
            }

            return *this;
         }

         ~SurfaceLease() noexcept
         {
            reset();
         }

         static SurfaceLease create(IGraphicsResourceKeeper& resources, const D2D1_SIZE_U& size)
         {
            return {resources, resources.createSurface(size)};
         }

         explicit operator bool() const noexcept
         {
            return m_surface != k_invalidSurface;
         }

         SurfaceId get() const noexcept
         {
            return m_surface;
         }

         void reset() noexcept
         {
            IGraphicsResourceKeeper* resources {std::exchange(m_resources, nullptr)};
            const SurfaceId surface {std::exchange(m_surface, k_invalidSurface)};
            if (resources && surface != k_invalidSurface)
               resources->destroySurface(surface);
         }

      private:

         IGraphicsResourceKeeper* m_resources {nullptr};
         SurfaceId                 m_surface {k_invalidSurface};
   };

   bool validCanvasSize(const D2D1_SIZE_U& size)
   {
      constexpr auto k_max {(std::numeric_limits<std::int32_t>::max)()};
      return size.width != 0 && size.height != 0
         && size.width <= static_cast<std::uint32_t>(k_max)
         && size.height <= static_cast<std::uint32_t>(k_max);
   }

   std::optional<std::uint32_t> canvasStride(const D2D1_SIZE_U& size)
   {
      constexpr std::uint32_t k_bytesPerPixel {4};
      constexpr auto k_max {(std::numeric_limits<std::uint32_t>::max)()};
      return size.width <= k_max / k_bytesPerPixel
         ? std::optional<std::uint32_t> {size.width * k_bytesPerPixel}
         : std::nullopt;
   }
}

// -----------------------------------------------------------------------------
// OImagePresenter::Impl Definition
// -----------------------------------------------------------------------------
struct OImagePresenter::Impl
{
   ObjectIdentity m_identity {L"ImagePresenterObject"};

   IRenderer&                 m_renderer;
   IGraphicsResourceKeeper&   m_resources;
   ISurfaceBitmapFactory&     m_bitmaps;

   Image           m_target {nullptr};
   SurfaceLease    m_surface;
   std::unique_ptr<ISurfaceBitmap> m_image;
   WriteableBitmap m_canvas  {nullptr};
   DispatcherTimer m_timer   {nullptr};

   // The read-only view effect baked into every canvas copy; null shows the
   // original pixels. Dropped by clear(), so each presented image opens clean.
   std::shared_ptr<const IPixelEffect> m_effect;

   // The timer's Tick delegate holds a raw pointer back to this Impl, so it must
   // never outlive it; stop it here in case teardown skips clear().
   Impl(IRenderer& renderer, IGraphicsResourceKeeper& resources, ISurfaceBitmapFactory& bitmaps) :
      m_renderer {renderer},
      m_resources {resources},
      m_bitmaps {bitmaps}
   {}

   ~Impl(void)
   {
      stopPlayback();
   }

   // Replace whatever is shown with 'sequence': build its surface + frames, draw
   // the first frame, hand it to the Image, and start playback if it animates.
   // Clearing first, unconditionally, keeps the contract honest: a failed
   // present leaves nothing shown — never a stale predecessor.
   bool present(const ImageSequence& sequence)
   {
      clear();
      if (!m_target || sequence.empty() || !build(sequence))
         return false;

      if (show())
         return true;

      clear();
      return false;
   }

   // Hand the built image to the XAML element: a fresh canvas with the first
   // frame on it, native sizing, and playback if it animates.
   bool show(void)
   {
      if (!prepareCanvas() || !blitCurrentFrame())
         return false;

      m_target.Source(m_canvas);
      sizeTargetToCanvas();
      startPlayback();
      return true;
   }

   // Pin the Image element's layout size to the canvas's pixel extent: the
   // content always exactly fills the element (an oversized image would
   // otherwise be clipped to the layout slot), so the host's viewport
   // transform alone decides the on-screen scale.
   void sizeTargetToCanvas(void)
   {
      m_target.Width(static_cast<double>(m_canvas.PixelWidth()));
      m_target.Height(static_cast<double>(m_canvas.PixelHeight()));
   }

   void resetTargetSize(void)
   {
      if (m_target) {
         m_target.Width(k_autoSize);
         m_target.Height(k_autoSize);
      }
   }

   // Create a surface sized to the image and upload its frames into it; the
   // surface must outlive m_image, so present() clears the previous one first.
   static D2D1_SIZE_U firstFrameSize(const ImageSequence& sequence)
   {
      const auto& image {sequence.frame(0).image()};
      return D2D1::SizeU(image.width(), image.height());
   }

   bool build(const ImageSequence& sequence)
   {
      const D2D1_SIZE_U size {firstFrameSize(sequence)};
      SurfaceLease surface {SurfaceLease::create(m_resources, size)};
      auto image {surface ? m_bitmaps.create(surface.get(), sequence) : nullptr};
      if (!image)
         return false;

      m_image = std::move(image);
      m_surface = std::move(surface);
      return true;
   }

   // A WriteableBitmap the exact pixel size of the image; each frame is copied
   // into it and the Image shows it at the element's (native) layout size.
   bool prepareCanvas(void)
   {
      const D2D1_SIZE_U size {m_image->pixelSize()};
      if (!validCanvasSize(size))
         return false;

      m_canvas = WriteableBitmap(static_cast<std::int32_t>(size.width),
                                  static_cast<std::int32_t>(size.height));
      return m_canvas != nullptr;
   }

   // Draw the current frame 1:1 into the surface, then copy it into the canvas.
   static D2D1_RECT_F frameRect(const D2D1_SIZE_U& size)
   {
      return D2D1::RectF(0.0f, 0.0f, static_cast<float>(size.width),
                                     static_cast<float>(size.height));
   }

   bool drawFrame(const D2D1_RECT_F& rect)
   {
      if (!m_renderer.beginDraw(m_surface.get()))
         return false;

      const bool drawn {m_renderer.clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f))
         && m_renderer.drawBitmap(rect, rect, m_image->currentFrame())};
      const bool ended {m_renderer.endDraw()};
      return drawn && ended;
   }

   bool blitCurrentFrame(void)
   {
      const D2D1_SIZE_U size {m_image->pixelSize()};
      return drawFrame(frameRect(size)) && copyToCanvas(size);
   }

   std::uint8_t* copySurface(const IBuffer& buffer, const D2D1_SIZE_U& size,
                             std::uint32_t stride)
   {
      if (!buffer || stride == 0 || size.height > buffer.Capacity() / stride)
         return nullptr;

      auto access {buffer.as<::Windows::Storage::Streams::IBufferByteAccess>()};
      std::uint8_t* bytes {nullptr};
      if (FAILED(access->Buffer(&bytes)) || !bytes)
         return nullptr;

      return m_renderer.copyPixels(m_surface.get(), bytes, stride, buffer.Capacity()) ? bytes : nullptr;
   }

   bool publishCanvas(std::uint8_t* bytes, const D2D1_SIZE_U& size, std::uint32_t stride)
   {
      applyEffect(bytes, size, stride);
      m_canvas.Invalidate();
      return true;
   }

   // Hand the rendered pixels to the WriteableBitmap's backing buffer and flush.
   bool copyToCanvas(const D2D1_SIZE_U& size)
   {
      const auto stride {canvasStride(size)};
      if (!stride)
         return false;

      const auto buffer {m_canvas.PixelBuffer()};
      std::uint8_t* bytes {copySurface(buffer, size, *stride)};
      return bytes ? publishCanvas(bytes, size, *stride) : false;
   }

   // The view effect touches only the canvas copy — the surface and the
   // uploaded frames keep the original pixels, so dropping it restores them.
   void applyEffect(std::uint8_t* bytes, const D2D1_SIZE_U& size, std::uint32_t stride) const
   {
      if (!m_effect)
         return;

      m_effect->apply({.pixels = bytes, .width = size.width,
                       .height = size.height, .stride = stride});
   }

   // Swap the active effect and refresh the frame on screen, so the change
   // (or its removal) is visible immediately.
   void setEffect(std::shared_ptr<const IPixelEffect> effect)
   {
      m_effect = std::move(effect);
      if (m_image && !blitCurrentFrame())
         clear();
   }

   // Animations get a repeating timer keyed to the current frame's delay; a still
   // draws once and needs none.
   void scheduleNextFrame(void)
   {
      m_timer.Interval(m_image->currentDelay());
      m_timer.Start();
   }

   void startPlayback(void)
   {
      if (!m_image->isAnimated())
         return;

      m_timer = DispatcherTimer();
      m_timer.Tick({this, &Impl::onFrameTick});
      scheduleNextFrame();
   }

   // Advance the animation; re-blit on a frame change and re-arm for the next
   // delay, or leave the timer stopped once a finite loop is exhausted.
   void onFrameTick(const IInspectable&, const IInspectable&)
   {
      m_timer.Stop();
      if (!m_image || !m_image->advance())
         return;

      if (blitCurrentFrame())
         scheduleNextFrame();
      else
         clear();
   }

   void stopPlayback(void)
   {
      if (!m_timer)
         return;

      m_timer.Stop();
      m_timer = nullptr;
   }

   // Stop any playback and release the current image before its surface, so the
   // surface's render target is free of the bitmaps that live on it.
   void clear(void)
   {
      stopPlayback();
      m_image.reset();
      m_effect.reset();
      releaseCanvas();
      m_surface.reset();
      resetTargetSize();
   }

   // Detach and drop the canvas so canvas() is honestly null while nothing is
   // shown — and a failed present leaves a blank target, not a stale frame.
   void releaseCanvas(void)
   {
      if (m_target)
         m_target.Source(nullptr);

      m_canvas = nullptr;
   }
};

// -----------------------------------------------------------------------------
// OImagePresenter Implementation
// -----------------------------------------------------------------------------
OImagePresenter::OImagePresenter() :
   OImagePresenter {ORenderer::getInstance(), OGraphicsResourceKeeper::getInstance(),
                    OSurfaceBitmapFactory::getInstance()}
{}
// -----------------------------------------------------------------------------
OImagePresenter::OImagePresenter(IRenderer& renderer, IGraphicsResourceKeeper& resources,
                                 ISurfaceBitmapFactory& bitmaps) :
   m_pImpl {std::make_unique<Impl>(renderer, resources, bitmaps)}
{}
// -----------------------------------------------------------------------------
OImagePresenter::~OImagePresenter() noexcept = default;
// -----------------------------------------------------------------------------
const std::wstring& OImagePresenter::getName(void) const
{
   return m_pImpl->m_identity.name();
}
// -----------------------------------------------------------------------------
void OImagePresenter::setName(const std::wstring& name)
{
   m_pImpl->m_identity.setName(name);
}
// -----------------------------------------------------------------------------
std::uint64_t OImagePresenter::getId(void) const
{
   return m_pImpl->m_identity.id();
}
// -----------------------------------------------------------------------------
void OImagePresenter::attach(const Image& target)
{
   m_pImpl->m_target = target;
}
// -----------------------------------------------------------------------------
bool OImagePresenter::present(const ImageSequence& sequence)
{
   return m_pImpl->present(sequence);
}
// -----------------------------------------------------------------------------
void OImagePresenter::clear(void)
{
   m_pImpl->clear();
}
// -----------------------------------------------------------------------------
void OImagePresenter::setEffect(std::shared_ptr<const IPixelEffect> effect)
{
   m_pImpl->setEffect(std::move(effect));
}
// -----------------------------------------------------------------------------
WriteableBitmap OImagePresenter::canvas(void) const
{
   return m_pImpl->m_canvas;
}
// -----------------------------------------------------------------------------
