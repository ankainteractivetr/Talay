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
#include "OFile.hpp"
#include "framework/Core/Object/ObjectIdentity.hpp"

#include <fstream>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace anka::Core::File;
using namespace anka::Core::Object;

// -----------------------------------------------------------------------------
// OFile::Impl Definition
// -----------------------------------------------------------------------------
struct OFile::Impl
{
	ObjectIdentity        m_identity;
	std::wstring          m_fileName;
	std::filesystem::path m_filePath;
	std::fstream          m_file;

	Impl() :
		m_identity {},
		m_fileName {},
		m_filePath {}
	{}

	Impl(const std::wstring& objectName,
		  const std::wstring& fileName,
		  const std::filesystem::path& filePath) :
		m_identity {objectName},
		m_fileName {fileName},
		m_filePath {filePath}
	{}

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

	const std::wstring& getFileName(void) const
	{
		return m_fileName;
	}

	void setFileName(const std::wstring& fileName)
	{
		m_fileName = fileName;
	}

	const std::filesystem::path& getFilePath(void) const
	{
		return m_filePath;
	}

	void setFilePath(const std::filesystem::path& pathName)
	{
		m_filePath = pathName;
	}

	bool openFile(void)
	{
		if (isFileOpen()) {
			return true;
		}

		return createDirectoriesIfNecessary() && openTheActualFile();
	}

	bool isFileOpen(void) const
	{
		return m_file.is_open();
	}

	bool closeFile(void)
	{
		if (!isFileOpen()) {
			return true;
		}

		m_file.clear();
		m_file.close();
		return !isFileOpen() && !m_file.fail();
	}

	bool writeToFile(const void* buffer, std::size_t size)
	{
		if (!isFileOpen() || (buffer == nullptr && size != 0) || !fitsStreamSize(size)) {
			return false;
		}

		if (size == 0) {
			return true;
		}

		m_file.write(static_cast<const char*>(buffer), static_cast<std::streamsize>(size));
		return m_file.good();
	}

	bool truncateFile(void)
	{
		if (!isFileOpen()) {
			return false;
		}

		const std::filesystem::path path {fullPath()};
		if (!closeFile()) {
			return false;
		}

		m_file.clear();
		m_file.open(path, std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
		return isFileOpen();
	}

	std::vector<unsigned char> readAllBytes(void)
	{
		if (!isFileOpen()) {
			return {};
		}

		m_file.clear();
		m_file.flush();
		if (!m_file) {
			return {};
		}

		const auto size {fileSize()};

		return size ? readBytes(*size) : std::vector<unsigned char> {};
	}

	bool createDirectoriesIfNecessary(void) const
	{
		if (m_filePath.empty()) {
			return true;
		}

		std::error_code error;
		std::filesystem::create_directories(m_filePath, error);
		return !error && std::filesystem::is_directory(m_filePath, error);
	}

	bool openTheActualFile(void)
	{
		m_file.clear();
		m_file.open(fullPath(), std::ios::binary | std::ios::in | std::ios::out | std::ios::ate);
		if (isFileOpen()) {
			return true;
		}

		m_file.clear();
		m_file.open(fullPath(), std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
		return isFileOpen();
	}

	static bool fitsStreamSize(std::size_t size)
	{
		constexpr auto maximum {(std::numeric_limits<std::streamsize>::max)()};
		return size <= static_cast<std::size_t>(maximum);
	}

	std::filesystem::path fullPath(void) const
	{
		return m_filePath / m_fileName;
	}

	std::optional<std::size_t> fileSize(void) const
	{
		std::error_code error;
		const auto size {std::filesystem::file_size(fullPath(), error)};
		if (error || size > (std::numeric_limits<std::size_t>::max)()
			|| !std::in_range<std::streamsize>(size)) {
			return std::nullopt;
		}

		return static_cast<std::size_t>(size);
	}

	std::vector<unsigned char> readBytes(std::size_t size)
	{
		if (size == 0) {
			return {};
		}

		std::vector<unsigned char> buffer(size);
		m_file.seekg(0, std::ios::beg);
		m_file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(size));
		if (m_file.gcount() != static_cast<std::streamsize>(size)) {
			return {};
		}

		return buffer;
	}
};

// -----------------------------------------------------------------------------
// OFile Implementation
// -----------------------------------------------------------------------------
OFile::OFile() :
	m_pImpl {std::make_unique<Impl>()}
{}
// -----------------------------------------------------------------------------
OFile::OFile(const std::wstring& objectName,
				 const std::wstring& fileName,
				 const std::filesystem::path& filePath) :
	m_pImpl {std::make_unique<Impl>(objectName, fileName, filePath)}
{}
// -----------------------------------------------------------------------------
OFile::~OFile() noexcept = default;
// -----------------------------------------------------------------------------
const std::wstring& OFile::getFileName(void) const
{
	return m_pImpl->getFileName();
}
// -----------------------------------------------------------------------------
void OFile::setFileName(const std::wstring& fileName)
{
	m_pImpl->setFileName(fileName);
}
// -----------------------------------------------------------------------------
const std::filesystem::path& OFile::getFilePath(void) const
{
	return m_pImpl->getFilePath();
}
// -----------------------------------------------------------------------------
void OFile::setFilePath(const std::filesystem::path& path)
{
	m_pImpl->setFilePath(path);
}
// -----------------------------------------------------------------------------
const std::wstring& OFile::getName(void) const
{
	return m_pImpl->getObjectName();
}
// -----------------------------------------------------------------------------
void OFile::setName(const std::wstring& name)
{
	m_pImpl->setObjectName(name);
}
// -----------------------------------------------------------------------------
std::uint64_t OFile::getId(void) const
{
	return m_pImpl->getObjectId();
}
// -----------------------------------------------------------------------------
bool OFile::open(void)
{
	return m_pImpl->openFile();
}
// -----------------------------------------------------------------------------
bool OFile::isOpen(void) const
{
	return m_pImpl->isFileOpen();
}
// -----------------------------------------------------------------------------
bool OFile::close(void)
{
	return m_pImpl->closeFile();
}
// -----------------------------------------------------------------------------
bool OFile::write(const void* buffer, std::size_t size)
{
	return m_pImpl->writeToFile(buffer, size);
}
// -----------------------------------------------------------------------------
bool OFile::truncate(void)
{
	return m_pImpl->truncateFile();
}
// -----------------------------------------------------------------------------
std::vector<unsigned char> OFile::readAll(void)
{
	return m_pImpl->readAllBytes();
}
// -----------------------------------------------------------------------------
