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
#include "BitmapConversion.hpp"

#include <robuffer.h>
#include <winrt/Windows.Storage.Streams.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

using anka::Graphics::Image::DecodedImage;
using winrt::Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap;


namespace
{
	constexpr std::size_t k_bytesPerPixel {4};

	std::size_t rowBytesFor(const DecodedImage& image) noexcept
	{
		return std::size_t {image.width()} * k_bytesPerPixel;
	}

	bool fitsCanvas(const DecodedImage& image) noexcept
	{
		constexpr auto k_maxCapacity {(std::numeric_limits<std::uint32_t>::max)()};
		const std::size_t rowBytes {rowBytesFor(image)};
		return rowBytes != 0 && image.height() <= k_maxCapacity / rowBytes;
	}

	bool validImage(const DecodedImage& image)
	{
		constexpr auto k_maxDimension {static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)())};
		return !image.empty() && image.width() <= k_maxDimension
			&& image.height() <= k_maxDimension && fitsCanvas(image);
	}

	void copyRow(const DecodedImage& image, std::uint8_t* target,
	             std::size_t row, std::size_t rowBytes)
	{
		const std::size_t sourceOffset {row * image.stride()};
		const auto source {image.bytes().subspan(sourceOffset, rowBytes)};
		std::memcpy(target + row * rowBytes, source.data(), source.size());
	}

	bool copyRows(const DecodedImage& image, std::uint8_t* target, std::size_t available)
	{
		if (image.empty() || !target)
			return false;

		const std::size_t rowBytes {rowBytesFor(image)};
		if (image.height() > available / rowBytes)
			return false;

		for (std::uint32_t row {0}; row < image.height(); ++row)
			copyRow(image, target, row, rowBytes);

		return true;
	}

	bool copyDecodedPixels(const DecodedImage& image, const WriteableBitmap& bitmap)
	{
		const auto buffer = bitmap.PixelBuffer();
		auto access = buffer.as<::Windows::Storage::Streams::IBufferByteAccess>();
		std::uint8_t* bytes {nullptr};
		if (FAILED(access->Buffer(&bytes)) || !copyRows(image, bytes, buffer.Capacity()))
			return false;

		bitmap.Invalidate();
		return true;
	}
}


// -----------------------------------------------------------------------------
// BitmapConversion Implementation
// -----------------------------------------------------------------------------
WriteableBitmap anka::GUI::Presentation::BitmapConversion::toWriteableBitmap(const DecodedImage& image)
{
	if (!validImage(image))
		return nullptr;

	WriteableBitmap bitmap(static_cast<std::int32_t>(image.width()),
	                       static_cast<std::int32_t>(image.height()));
	return copyDecodedPixels(image, bitmap) ? bitmap : nullptr;
}
// -----------------------------------------------------------------------------
