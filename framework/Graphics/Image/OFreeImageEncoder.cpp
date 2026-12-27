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
#include "OFreeImageEncoder.hpp"

#include "FreeImage.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>

using namespace anka::Graphics::Image;


// FreeImage plumbing, file-local so FreeImage.h never leaks beyond this unit.
namespace
{
	// RAII over an FIBITMAP* (Effective C++ Item 13): the handle frees itself on
	// scope exit, so every early return below stays leak-free.
	struct DibDeleter
	{
		void operator()(FIBITMAP* dib) const noexcept
		{
			FreeImage_Unload(dib);
		}
	};

	using ScopedDib = std::unique_ptr<FIBITMAP, DibDeleter>;

	// Recover a straight-alpha channel value from a premultiplied one
	// (c = c_premul * 255 / a), rounded and clamped. a == 0 yields 0.
	std::uint8_t unpremultiply(std::uint8_t channel, std::uint8_t alpha)
	{
		if (alpha == 0)
			return 0;

		const unsigned value {(channel * 255u + alpha / 2u) / alpha};
		return static_cast<std::uint8_t>(value < 255u ? value : 255u);
	}

	void copyPixel(BYTE* destination, const std::byte* source)
	{
		const auto* pixel {reinterpret_cast<const std::uint8_t*>(source)};
		destination[FI_RGBA_BLUE] = unpremultiply(pixel[0], pixel[3]);
		destination[FI_RGBA_GREEN] = unpremultiply(pixel[1], pixel[3]);
		destination[FI_RGBA_RED] = unpremultiply(pixel[2], pixel[3]);
		destination[FI_RGBA_ALPHA] = pixel[3];
	}

	// Copy one BGRA scanline, undoing premultiplication. Source and destination are
	// both byte-order BGRA; only the colour channels are scaled, alpha is verbatim.
	void copyScanline(BYTE* destination, std::span<const std::byte> source,
	                  std::uint32_t width)
	{
		for (std::uint32_t pixel {0}; pixel < width; ++pixel)
			copyPixel(destination + pixel * 4, source.data() + pixel * 4);
	}

	bool copyRows(FIBITMAP* dib, const DecodedImage& image)
	{
		const std::size_t rowBytes {static_cast<std::size_t>(image.width()) * 4};
		for (std::uint32_t row {0}; row < image.height(); ++row) {
			BYTE* destination {FreeImage_GetScanLine(dib, static_cast<int>(image.height() - 1 - row))};
			if (!destination)
				return false;

			copyScanline(destination, image.bytes().subspan(std::size_t {row} * image.stride(), rowBytes), image.width());
		}
		return true;
	}

	bool supportedDimensions(const DecodedImage& image) noexcept
	{
		constexpr auto k_max {(std::numeric_limits<int>::max)()};
		return !image.empty() && image.width() <= static_cast<std::uint32_t>(k_max)
			&& image.height() <= static_cast<std::uint32_t>(k_max);
	}

	// Build a 32-bit FreeImage bitmap from the decoded pixels. DecodedImage is
	// top-down while FreeImage is bottom-up, so source row y lands on scanline
	// (height-1-y) — that single index flips the image as it is copied.
	ScopedDib buildBitmap(const DecodedImage& image)
	{
		if (!supportedDimensions(image))
			return nullptr;

		ScopedDib dib {FreeImage_Allocate(static_cast<int>(image.width()),
		                                  static_cast<int>(image.height()), 32)};
		if (!dib || !copyRows(dib.get(), image))
			return nullptr;

		return dib;
	}

	// Reduce the bitmap to the deepest pixel format the target codec can export:
	// keep 32-bit where supported, else drop alpha to 24-bit (JPEG, plain BMP, ...),
	// else quantise to an 8-bit palette (GIF). The codec answers what it supports,
	// so no format is hard-coded here.
	ScopedDib fitToFormat(ScopedDib dib, FREE_IMAGE_FORMAT format)
	{
		if (!dib || FreeImage_FIFSupportsExportBPP(format, 32))
			return dib;

		ScopedDib rgb {FreeImage_ConvertTo24Bits(dib.get())};
		if (!rgb || FreeImage_FIFSupportsExportBPP(format, 24))
			return rgb;

		return ScopedDib {FreeImage_ColorQuantize(rgb.get(), FIQ_WUQUANT)};
	}

	// FreeImage chooses the codec from a filename, so an extension is turned into a
	// throwaway one ("thumb.<ext>"); the leading dot is added when the caller omitted
	// it, so both ".PNG" and "png" map the same way.
	std::wstring synthesizeFilename(const std::wstring& extension)
	{
		const std::wstring dotted = (!extension.empty() && extension.front() == L'.') ? extension : (L"." + extension);
		return L"thumb" + dotted;
	}

	// FreeImage's format names are ASCII (FreeImage_GetFormatFromFIF), so a plain
	// char-by-char widen is exact here.
	std::wstring widen(const char* text)
	{
		return text ? std::wstring(text, text + std::strlen(text)) : std::wstring{};
	}
}


// -----------------------------------------------------------------------------
// OFreeImageEncoder Implementation
// -----------------------------------------------------------------------------
bool OFreeImageEncoder::encode(const DecodedImage& image, const std::wstring& path) const
{
	if (image.empty())
		return false;

	const FREE_IMAGE_FORMAT format {FreeImage_GetFIFFromFilenameU(path.c_str())};
	if (format == FIF_UNKNOWN || !FreeImage_FIFSupportsWriting(format))
		return false;

	ScopedDib dib {fitToFormat(buildBitmap(image), format)};
	return dib && FreeImage_SaveU(format, dib.get(), path.c_str(), 0) != FALSE;
}
// -----------------------------------------------------------------------------
std::wstring OFreeImageEncoder::encodableFormatKey(const std::wstring& extension) const
{
	const std::wstring filename = synthesizeFilename(extension);
	const FREE_IMAGE_FORMAT format = FreeImage_GetFIFFromFilenameU(filename.c_str());
	if (format == FIF_UNKNOWN || !FreeImage_FIFSupportsWriting(format))
		return {};

	return widen(FreeImage_GetFormatFromFIF(format));
}
// -----------------------------------------------------------------------------
