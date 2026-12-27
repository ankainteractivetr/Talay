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
#include "OWicImageThumbnailer.hpp"
#include "OImageFileReader.hpp"
#include "framework/Core/Object/ObjectIdentity.hpp"

#include <wincodec.h>
#include <winrt/base.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "ole32.lib") // CoCreateInstance

using namespace anka::Graphics::Image;
using namespace anka::Core::Object;


// WIC plumbing, file-local so COM never leaks beyond this translation unit. It
// mirrors the still-decode path of OWicImageDecoder but adds a scaling step, so a
// folder of large photos costs only thumbnail-sized buffers.
namespace
{
	constexpr std::uint32_t k_bytesPerPixel = 4;   // 32bpp PBGRA

	struct Extent
	{
		UINT width  {0};
		UINT height {0};
	};

	struct PixelLayout
	{
		UINT stride {0};
		UINT bytes  {0};
	};

	struct DecodedLayout
	{
		Extent extent;
		UINT   bytes {0};
	};

	bool valid(Extent extent)
	{
		return extent.width != 0 && extent.height != 0;
	}

	bool same(Extent left, Extent right)
	{
		return left.width == right.width && left.height == right.height;
	}

	std::optional<Extent> extentOf(IWICBitmapSource* source)
	{
		Extent extent;
		if (!source || FAILED(source->GetSize(&extent.width, &extent.height)) || !valid(extent))
			return std::nullopt;

		return extent;
	}

	std::optional<PixelLayout> pixelLayout(Extent extent)
	{
		constexpr UINT k_max {(std::numeric_limits<UINT>::max)()};
		if (!valid(extent) || extent.width > k_max / k_bytesPerPixel)
			return std::nullopt;

		const UINT stride {extent.width * k_bytesPerPixel};
		const std::uint64_t bytes {static_cast<std::uint64_t>(stride) * extent.height};
		return bytes <= k_max ? std::optional<PixelLayout>{PixelLayout {stride, static_cast<UINT>(bytes)}} : std::nullopt;
	}

	std::optional<DecodedLayout> decodedLayout(const DecodedImage& image)
	{
		if (image.empty() || image.byteCount() > (std::numeric_limits<UINT>::max)())
			return std::nullopt;

		return DecodedLayout {{image.width(), image.height()},
		                      static_cast<UINT>(image.byteCount())};
	}

	BYTE* wicBytes(const DecodedImage& image) noexcept
	{
		return reinterpret_cast<BYTE*>(const_cast<std::byte*>(image.bytes().data()));
	}

	winrt::com_ptr<IWICImagingFactory> createFactory(void)
	{
		winrt::com_ptr<IWICImagingFactory> factory;
		CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
		                 IID_IWICImagingFactory, factory.put_void());
		return factory;
	}

	// Null when WIC has no codec for this file — the cue to fall back to the full
	// reader chain (which also fields the FreeImage-only formats).
	winrt::com_ptr<IWICBitmapDecoder> openDecoder(IWICImagingFactory* factory, const std::wstring& path)
	{
		winrt::com_ptr<IWICBitmapDecoder> decoder;
		factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
		                                   WICDecodeMetadataCacheOnDemand, decoder.put());
		return decoder;
	}

	winrt::com_ptr<IWICBitmapFrameDecode> firstFrame(IWICBitmapDecoder* decoder)
	{
		winrt::com_ptr<IWICBitmapFrameDecode> frame;
		decoder->GetFrame(0, frame.put());
		return frame;
	}

	// The largest size that fits within a 'maxEdge' square while keeping the aspect
	// ratio; images already small enough are left at their own size (no upscaling).
	UINT scaledSide(UINT side, UINT longest, UINT maxEdge)
	{
		const std::uint64_t numerator {static_cast<std::uint64_t>(side) * maxEdge + longest / 2};
		return (std::max)(1u, static_cast<UINT>(numerator / longest));
	}

	Extent scaledExtent(Extent source, std::uint32_t maxEdge)
	{
		const UINT longest {(std::max)(source.width, source.height)};
		return {scaledSide(source.width, longest, maxEdge),
		        scaledSide(source.height, longest, maxEdge)};
	}

	Extent fitWithin(Extent source, std::uint32_t maxEdge)
	{
		if (!valid(source) || maxEdge == 0)
			return {};

		const UINT longest {(std::max)(source.width, source.height)};
		return longest <= maxEdge ? source : scaledExtent(source, maxEdge);
	}

	// The frame itself when no scaling is needed, otherwise a Fant-resampled scaler
	// over it — either way an IWICBitmapSource the converter can consume uniformly.
	winrt::com_ptr<IWICBitmapSource> share(IWICBitmapSource* source)
	{
		winrt::com_ptr<IWICBitmapSource> shared;
		shared.copy_from(source);
		return shared;
	}

	winrt::com_ptr<IWICBitmapSource> scaledSource(IWICImagingFactory* factory,
	                                               IWICBitmapSource* source, Extent target)
	{
		winrt::com_ptr<IWICBitmapScaler> scaler;
		if (FAILED(factory->CreateBitmapScaler(scaler.put()))
			|| FAILED(scaler->Initialize(source, target.width, target.height, WICBitmapInterpolationModeFant)))
			return nullptr;

		return scaler.as<IWICBitmapSource>();
	}

	winrt::com_ptr<IWICBitmapSource> scaleToFit(IWICImagingFactory* factory,
	                                            IWICBitmapSource* source, Extent target)
	{
		const auto actual {extentOf(source)};
		if (!factory || !actual || !valid(target))
			return nullptr;

		return same(*actual, target) ? share(source) : scaledSource(factory, source, target);
	}

	// Normalise to premultiplied BGRA, the one layout the rest of the pipeline (and
	// WriteableBitmap) consumes.
	winrt::com_ptr<IWICBitmapSource> toPremultipliedBgra(IWICImagingFactory* factory, IWICBitmapSource* source)
	{
		winrt::com_ptr<IWICFormatConverter> converter;
		if (!factory || !source || FAILED(factory->CreateFormatConverter(converter.put())))
			return nullptr;

		if (FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
		                                 nullptr, 0.0, WICBitmapPaletteTypeCustom)))
			return nullptr;

		return converter.as<IWICBitmapSource>();
	}

	DecodedImage copyOut(IWICBitmapSource* source)
	{
		const auto extent {extentOf(source)};
		const auto layout {extent ? pixelLayout(*extent) : std::nullopt};
		if (!layout)
			return {};

		std::vector<std::byte> pixels(layout->bytes);
		if (FAILED(source->CopyPixels(nullptr, layout->stride, layout->bytes,
		                              reinterpret_cast<BYTE*>(pixels.data()))))
			return {};

		return DecodedImage {std::move(pixels), extent->width, extent->height, layout->stride};
	}

	DecodedImage convertScaled(IWICImagingFactory* factory, IWICBitmapSource* source, Extent target)
	{
		const auto fitted {scaleToFit(factory, source, target)};
		const auto bgra {fitted ? toPremultipliedBgra(factory, fitted.get()) : nullptr};
		return bgra ? copyOut(bgra.get()) : DecodedImage {};
	}

	// Decode → scale → normalise; empty on any WIC miss so the caller can fall back.
	DecodedImage decodeScaled(const std::wstring& path, std::uint32_t maxEdge)
	{
		if (maxEdge == 0)
			return {};

		const auto factory = createFactory();
		const auto decoder = factory ? openDecoder(factory.get(), path) : nullptr;
		const auto frame   = decoder ? firstFrame(decoder.get()) : nullptr;
		const auto source  = frame ? extentOf(frame.get()) : std::nullopt;
		if (!source)
			return {};

		return convertScaled(factory.get(), frame.get(), fitWithin(*source, maxEdge));
	}

	winrt::com_ptr<IWICBitmap> bitmapFromMemory(IWICImagingFactory* factory, const DecodedImage& image)
	{
		const auto layout {decodedLayout(image)};
		if (!factory || !layout)
			return nullptr;

		winrt::com_ptr<IWICBitmap> bitmap;
		const HRESULT created {factory->CreateBitmapFromMemory(layout->extent.width, layout->extent.height,
			GUID_WICPixelFormat32bppPBGRA, image.stride(), layout->bytes, wicBytes(image), bitmap.put())};
		return SUCCEEDED(created) ? bitmap : nullptr;
	}

	DecodedImage scaleDecoded(const DecodedImage& image, Extent target)
	{
		const auto factory {createFactory()};
		const auto bitmap {factory ? bitmapFromMemory(factory.get(), image) : nullptr};
		return bitmap ? convertScaled(factory.get(), bitmap.get(), target) : DecodedImage {};
	}

	DecodedImage fallbackThumbnail(const std::wstring& path, std::uint32_t maxEdge)
	{
		DecodedImage image {OImageFileReader::getInstance().read(path)};
		const auto layout {decodedLayout(image)};
		if (!layout)
			return {};

		const Extent target {fitWithin(layout->extent, maxEdge)};
		if (same(layout->extent, target))
			return image;

		return scaleDecoded(image, target);
	}
}


// -----------------------------------------------------------------------------
// OWicImageThumbnailer::Impl Definition
// -----------------------------------------------------------------------------
struct OWicImageThumbnailer::Impl
{
	ObjectIdentity m_identity {L"WicImageThumbnailerObject"};

	const std::wstring& getObjectName(void) const
	{
		return m_identity.name();
	}

	void setObjectName(const std::wstring& name)
	{
		m_identity.setName(name);
	}

	std::uint64_t getObjectId(void) const
	{
		return m_identity.id();
	}

	// Prefer the cheap scaled WIC decode; fall back to the full reader chain so the
	// reel still shows formats only FreeImage can open (the RAW family, ...).
	DecodedImage thumbnail(const std::wstring& path, std::uint32_t maxEdge) const
	{
		if (maxEdge == 0)
			return {};

		DecodedImage scaled {decodeScaled(path, maxEdge)};
		if (!scaled.empty())
			return scaled;

		return fallbackThumbnail(path, maxEdge);
	}
};

// -----------------------------------------------------------------------------
// OWicImageThumbnailer Implementation
// -----------------------------------------------------------------------------
OWicImageThumbnailer::OWicImageThumbnailer() :
	m_pImpl {std::make_unique<Impl>()}
{}
// -----------------------------------------------------------------------------
OWicImageThumbnailer::~OWicImageThumbnailer() noexcept = default;
// -----------------------------------------------------------------------------
OWicImageThumbnailer& OWicImageThumbnailer::getInstance()
{
	static OWicImageThumbnailer s_instance;
	return s_instance;
}
// -----------------------------------------------------------------------------
const std::wstring& OWicImageThumbnailer::getName(void) const
{
	return m_pImpl->getObjectName();
}
// -----------------------------------------------------------------------------
void OWicImageThumbnailer::setName(const std::wstring& name)
{
	m_pImpl->setObjectName(name);
}
// -----------------------------------------------------------------------------
std::uint64_t OWicImageThumbnailer::getId(void) const
{
	return m_pImpl->getObjectId();
}
// -----------------------------------------------------------------------------
DecodedImage OWicImageThumbnailer::thumbnail(const std::wstring& path, std::uint32_t maxEdge) const
{
	return m_pImpl->thumbnail(path, maxEdge);
}
// -----------------------------------------------------------------------------
