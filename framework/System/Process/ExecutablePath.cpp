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
#include "ExecutablePath.hpp"
#include "framework/System/Windows/windows.hpp"

#include <cstddef>
#include <string>
#include <utility>

namespace
{
   constexpr std::size_t k_initialPathCapacity {MAX_PATH};
   constexpr std::size_t k_maxPathCapacity {32'768};

   enum class PathReadResult
   {
      Complete,
      TooSmall,
      Failed
   };

   PathReadResult readExecutablePath(std::wstring& buffer)
   {
      const DWORD length {GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()))};
      if (length == 0)
         return PathReadResult::Failed;

      if (length == buffer.size())
         return PathReadResult::TooSmall;

      buffer.resize(length);
      return PathReadResult::Complete;
   }

   bool growPathBuffer(std::wstring& buffer)
   {
      if (buffer.size() >= k_maxPathCapacity)
         return false;

      const std::size_t doubled {buffer.size() * 2};
      buffer.resize(doubled < k_maxPathCapacity ? doubled : k_maxPathCapacity);
      return true;
   }
}

// -----------------------------------------------------------------------------
std::filesystem::path anka::System::Process::executablePath(void)
{
   std::wstring buffer(k_initialPathCapacity, L'\0');
   PathReadResult result;

   do {
      result = readExecutablePath(buffer);
   } while (result == PathReadResult::TooSmall && growPathBuffer(buffer));

   return result == PathReadResult::Complete
      ? std::filesystem::path {std::move(buffer)} : std::filesystem::path {};
}
// -----------------------------------------------------------------------------
std::filesystem::path anka::System::Process::executableDirectory(void)
{
   return executablePath().parent_path();
}
// -----------------------------------------------------------------------------
