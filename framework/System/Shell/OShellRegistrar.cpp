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
#include "OShellRegistrar.hpp"
#include "framework/Core/Object/ObjectIdentity.hpp"
#include "framework/System/Windows/windows.hpp"

#include <shlobj.h>

#include <algorithm>
#include <cwctype>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Shell32.lib")

using namespace anka::Core::Object;
using namespace anka::System::Shell;

// -----------------------------------------------------------------------------
// Registry primitives -- the only place raw advapi32 calls live. Every helper
// is idempotent: writing overwrites, deleting something absent is a success.
// -----------------------------------------------------------------------------
namespace
{
   struct RegistryKeyDeleter
   {
      void operator()(HKEY key) const noexcept
      {
         RegCloseKey(key);
      }
   };

   using RegistryKey = std::unique_ptr<std::remove_pointer_t<HKEY>, RegistryKeyDeleter>;

   HKEY rootOf(RegistryScope scope)
   {
      return scope == RegistryScope::LocalMachine ? HKEY_LOCAL_MACHINE
                                                  : HKEY_CURRENT_USER;
   }

   // Extensions are normalised to lowercase: the registry compares without
   // case, but lowercase keys are the convention every tool expects.
   std::wstring lowered(std::wstring text)
   {
      std::transform(text.begin(), text.end(), text.begin(),
                     [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
      return text;
   }

   bool isMissing(LSTATUS status)
   {
      return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
   }

   RegistryKey createWritableKey(HKEY root, const std::wstring& keyPath)
   {
      HKEY key {nullptr};
      const LSTATUS status {RegCreateKeyExW(root, keyPath.c_str(), 0, nullptr, 0,
                                            KEY_SET_VALUE, nullptr, &key, nullptr)};
      return status == ERROR_SUCCESS ? RegistryKey {key} : RegistryKey {};
   }

   RegistryKey openKey(HKEY root, const std::wstring& keyPath, REGSAM access,
                       LSTATUS& status)
   {
      HKEY key {nullptr};
      status = RegOpenKeyExW(root, keyPath.c_str(), 0, access, &key);
      return status == ERROR_SUCCESS ? RegistryKey {key} : RegistryKey {};
   }

   std::optional<DWORD> registryByteCount(std::wstring_view data)
   {
      constexpr auto maximum {(std::numeric_limits<DWORD>::max)()};
      if (data.size() > maximum / sizeof(wchar_t) - 1) {
         return std::nullopt;
      }

      return static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t));
   }

   bool setString(HKEY key, const wchar_t* valueName, const std::wstring& data, DWORD bytes)
   {
      const auto* raw {reinterpret_cast<const BYTE*>(data.c_str())};
      return RegSetValueExW(key, valueName, 0, REG_SZ, raw, bytes) == ERROR_SUCCESS;
   }

   // Create-or-open 'keyPath' and set one string value; nullptr value name
   // addresses the key's default value.
   bool writeValue(HKEY root, const std::wstring& keyPath,
                   const wchar_t* valueName, const std::wstring& data)
   {
      const auto bytes {registryByteCount(data)};
      if (!bytes)
         return false;

      const RegistryKey key {createWritableKey(root, keyPath)};
      return key && setString(key.get(), valueName, data, *bytes);
   }

   bool deleteTree(HKEY root, const std::wstring& keyPath)
   {
      const LSTATUS status {RegDeleteTreeW(root, keyPath.c_str())};
      return status == ERROR_SUCCESS || isMissing(status);
   }

   bool deleteValue(HKEY root, const std::wstring& keyPath, const std::wstring& valueName)
   {
      LSTATUS status {ERROR_SUCCESS};
      const RegistryKey key {openKey(root, keyPath, KEY_SET_VALUE, status)};
      if (isMissing(status))
         return true;
      if (!key)
         return false;

      status = RegDeleteValueW(key.get(), valueName.c_str());
      return status == ERROR_SUCCESS || isMissing(status);
   }

   std::optional<DWORD> valueSize(HKEY root, const std::wstring& keyPath,
                                  const wchar_t* valueName)
   {
      DWORD bytes {0};
      const LSTATUS status {RegGetValueW(root, keyPath.c_str(), valueName,
                                         RRF_RT_REG_SZ, nullptr, nullptr, &bytes)};
      return status == ERROR_SUCCESS ? std::optional<DWORD> {bytes} : std::nullopt;
   }

   std::optional<std::wstring> readSizedValue(HKEY root, const std::wstring& keyPath,
                                               const wchar_t* valueName, DWORD size)
   {
      std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 1, L'\0');
      DWORD bytes {size};
      const LSTATUS status {RegGetValueW(root, keyPath.c_str(), valueName,
                                         RRF_RT_REG_SZ, nullptr, buffer.data(), &bytes)};
      return status == ERROR_SUCCESS ? std::optional<std::wstring> {buffer.data()} : std::nullopt;
   }

   std::optional<std::wstring> readValue(HKEY root, const std::wstring& keyPath,
                                          const wchar_t* valueName)
   {
      const auto size {valueSize(root, keyPath, valueName)};
      if (!size)
         return std::nullopt;

      return readSizedValue(root, keyPath, valueName, *size);
   }

   bool valueEquals(HKEY root, const std::wstring& keyPath, const wchar_t* valueName,
                    const std::wstring& expected)
   {
      const auto actual {readValue(root, keyPath, valueName)};
      return actual && *actual == expected;
   }

   bool optionalValueMatches(HKEY root, const std::wstring& keyPath,
                             const wchar_t* valueName, const std::wstring& expected)
   {
      const auto actual {readValue(root, keyPath, valueName)};
      return expected.empty() ? !actual : actual && *actual == expected;
   }

   // Tell Explorer the association landscape changed, so menus and icons
   // refresh without a logoff.
   void notifyShell(void)
   {
      SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
   }

   //
   // Key-path builders -- the registry layout in one place.
   //

   std::wstring classesPath(const std::wstring& tail)
   {
      return L"Software\\Classes\\" + tail;
   }

   std::wstring capabilitiesPath(const std::wstring& applicationName)
   {
      return L"Software\\" + applicationName + L"\\Capabilities";
   }

   std::wstring verbPath(const std::wstring& extension, const std::wstring& verbId)
   {
      return classesPath(L"SystemFileAssociations\\" + lowered(extension) + L"\\shell\\" + verbId);
   }

   bool isExtension(std::wstring_view extension)
   {
      return extension.size() > 1 && extension.front() == L'.';
   }

   template <typename Spec, typename Predicate>
   bool allExtensions(const Spec& spec, Predicate predicate)
   {
      return !spec.extensions.empty()
          && std::all_of(spec.extensions.begin(), spec.extensions.end(), std::move(predicate));
   }

   bool validAssociationIdentity(const AssociationSpec& spec)
   {
      return !spec.applicationName.empty() && !spec.progId.empty()
          && allExtensions(spec, isExtension);
   }

   bool validAssociation(const AssociationSpec& spec)
   {
      return validAssociationIdentity(spec) && !spec.friendlyName.empty()
          && !spec.openCommand.empty();
   }

   bool validVerbIdentity(const VerbSpec& spec)
   {
      return !spec.verbId.empty() && allExtensions(spec, isExtension);
   }

   bool validVerb(const VerbSpec& spec)
   {
      return validVerbIdentity(spec) && !spec.caption.empty() && !spec.command.empty();
   }

   bool writeOptionalValue(HKEY root, const std::wstring& keyPath,
                           const std::wstring& valueName, const std::wstring& data)
   {
      return data.empty() ? deleteValue(root, keyPath, valueName)
                          : writeValue(root, keyPath, valueName.c_str(), data);
   }

   bool writeOptionalDefault(HKEY root, const std::wstring& keyPath,
                             const std::wstring& data)
   {
      return data.empty() ? deleteTree(root, keyPath)
                          : writeValue(root, keyPath, nullptr, data);
   }
}

// -----------------------------------------------------------------------------
// OShellRegistrar::Impl Definition
// -----------------------------------------------------------------------------
struct OShellRegistrar::Impl
{
   ObjectIdentity m_identity {L"ShellRegistrarObject"};

   // The ProgId: what "opening with this application" means.
   bool writeProgId(const AssociationSpec& spec) const
   {
      HKEY root {rootOf(spec.scope)};
      const std::wstring base {classesPath(spec.progId)};
      bool ok {writeValue(root, base, nullptr, spec.friendlyName)};
      ok = writeOptionalDefault(root, base + L"\\DefaultIcon", spec.iconResource) && ok;
      return writeValue(root, base + L"\\shell\\open\\command", nullptr, spec.openCommand) && ok;
   }

   // Each extension lists the ProgId among its "Open with" candidates.
   bool writeOpenWithLists(const AssociationSpec& spec) const
   {
      bool ok {true};
      for (const std::wstring& extension : spec.extensions)
         ok = writeValue(rootOf(spec.scope),
                         classesPath(lowered(extension) + L"\\OpenWithProgids"),
                         spec.progId.c_str(), L"") && ok;

      return ok;
   }

   // The Capabilities entry puts the application on the Default Apps page.
   bool writeCapabilities(const AssociationSpec& spec) const
   {
      HKEY root {rootOf(spec.scope)};
      const std::wstring capabilities {capabilitiesPath(spec.applicationName)};

      bool ok {writeValue(root, capabilities, L"ApplicationName", spec.applicationName)};
      ok = writeValue(root, capabilities, L"ApplicationDescription", spec.applicationDescription) && ok;

      for (const std::wstring& extension : spec.extensions)
         ok = writeValue(root, capabilities + L"\\FileAssociations",
                         lowered(extension).c_str(), spec.progId) && ok;

      return ok;
   }

   bool writeRegisteredApplication(const AssociationSpec& spec) const
   {
      return writeValue(rootOf(spec.scope), L"Software\\RegisteredApplications",
                        spec.applicationName.c_str(), capabilitiesPath(spec.applicationName));
   }

   bool registerOpenWith(const AssociationSpec& spec) const
   {
      if (!validAssociation(spec))
         return false;

      bool ok {writeProgId(spec)};
      ok = writeOpenWithLists(spec) && ok;
      ok = writeCapabilities(spec) && ok;
      ok = writeRegisteredApplication(spec) && ok;

      notifyShell();
      return ok;
   }

   bool removeOpenWithLists(const AssociationSpec& spec) const
   {
      bool ok {true};
      for (const std::wstring& extension : spec.extensions)
         ok = deleteValue(rootOf(spec.scope),
                          classesPath(lowered(extension) + L"\\OpenWithProgids"),
                          spec.progId) && ok;

      return ok;
   }

   // The inverse of registerOpenWith. Only the Capabilities subtree is removed,
   // not Software\<app> itself -- the application may keep other state there.
   bool unregisterOpenWith(const AssociationSpec& spec) const
   {
      if (!validAssociationIdentity(spec))
         return false;

      HKEY root {rootOf(spec.scope)};
      bool ok {deleteTree(root, classesPath(spec.progId))};

      ok = removeOpenWithLists(spec) && ok;
      ok = deleteTree(root, capabilitiesPath(spec.applicationName)) && ok;
      ok = deleteValue(root, L"Software\\RegisteredApplications", spec.applicationName) && ok;

      notifyShell();
      return ok;
   }

   bool progIdMatches(const AssociationSpec& spec) const
   {
      HKEY root {rootOf(spec.scope)};
      const std::wstring base {classesPath(spec.progId)};
      return valueEquals(root, base, nullptr, spec.friendlyName)
          && valueEquals(root, base + L"\\shell\\open\\command", nullptr, spec.openCommand)
          && optionalValueMatches(root, base + L"\\DefaultIcon", nullptr, spec.iconResource);
   }

   bool openWithListsMatch(const AssociationSpec& spec) const
   {
      HKEY root {rootOf(spec.scope)};
      return allExtensions(spec, [&](const std::wstring& extension) {
         return valueEquals(root, classesPath(lowered(extension) + L"\\OpenWithProgids"),
                            spec.progId.c_str(), L"");
      });
   }

   bool capabilitiesMatch(const AssociationSpec& spec) const
   {
      HKEY root {rootOf(spec.scope)};
      const std::wstring base {capabilitiesPath(spec.applicationName)};
      return valueEquals(root, base, L"ApplicationName", spec.applicationName)
          && valueEquals(root, base, L"ApplicationDescription", spec.applicationDescription)
          && capabilityAssociationsMatch(root, base, spec);
   }

   static bool capabilityAssociationsMatch(HKEY root, const std::wstring& base,
                                            const AssociationSpec& spec)
   {
      return allExtensions(spec, [&](const std::wstring& extension) {
         return valueEquals(root, base + L"\\FileAssociations", lowered(extension).c_str(), spec.progId);
      });
   }

   bool registeredApplicationMatches(const AssociationSpec& spec) const
   {
      return valueEquals(rootOf(spec.scope), L"Software\\RegisteredApplications",
                         spec.applicationName.c_str(), capabilitiesPath(spec.applicationName));
   }

   bool isOpenWithRegistered(const AssociationSpec& spec) const
   {
      if (!validAssociation(spec))
         return false;

      return progIdMatches(spec) && openWithListsMatch(spec)
          && capabilitiesMatch(spec) && registeredApplicationMatches(spec);
   }

   // MultiSelectModel = Player lifts Explorer's default 15-item cap, so large
   // multi-selections still invoke the verb for every file.
   bool writeVerbFor(const std::wstring& extension, const VerbSpec& spec) const
   {
      HKEY root {rootOf(spec.scope)};
      const std::wstring base {verbPath(extension, spec.verbId)};

      bool ok {writeValue(root, base, nullptr, spec.caption)};
      ok = writeValue(root, base, L"MultiSelectModel", L"Player") && ok;
      ok = writeOptionalValue(root, base, L"Icon", spec.iconResource) && ok;
      return writeValue(root, base + L"\\command", nullptr, spec.command) && ok;
   }

   bool registerVerb(const VerbSpec& spec) const
   {
      if (!validVerb(spec))
         return false;

      bool ok {true};
      for (const std::wstring& extension : spec.extensions)
         ok = writeVerbFor(extension, spec) && ok;

      notifyShell();
      return ok;
   }

   bool unregisterVerb(const VerbSpec& spec) const
   {
      if (!validVerbIdentity(spec))
         return false;

      bool ok {true};
      for (const std::wstring& extension : spec.extensions)
         ok = deleteTree(rootOf(spec.scope), verbPath(extension, spec.verbId)) && ok;

      notifyShell();
      return ok;
   }

   bool verbMatches(const std::wstring& extension, const VerbSpec& spec) const
   {
      HKEY root {rootOf(spec.scope)};
      const std::wstring base {verbPath(extension, spec.verbId)};
      return valueEquals(root, base, nullptr, spec.caption)
          && valueEquals(root, base, L"MultiSelectModel", L"Player")
          && optionalValueMatches(root, base, L"Icon", spec.iconResource)
          && valueEquals(root, base + L"\\command", nullptr, spec.command);
   }

   bool isVerbRegistered(const VerbSpec& spec) const
   {
      if (!validVerb(spec))
         return false;

      return allExtensions(spec, [&](const std::wstring& extension) {
         return verbMatches(extension, spec);
      });
   }
};

// -----------------------------------------------------------------------------
// OShellRegistrar Implementation
// -----------------------------------------------------------------------------
OShellRegistrar::OShellRegistrar() :
   m_pImpl {std::make_unique<Impl>()}
{}
// -----------------------------------------------------------------------------
OShellRegistrar::~OShellRegistrar() noexcept = default;
// -----------------------------------------------------------------------------
OShellRegistrar& OShellRegistrar::getInstance()
{
   static OShellRegistrar s_instance;
   return s_instance;
}
// -----------------------------------------------------------------------------
const std::wstring& OShellRegistrar::getName(void) const
{
   return m_pImpl->m_identity.name();
}
// -----------------------------------------------------------------------------
void OShellRegistrar::setName(const std::wstring& name)
{
   m_pImpl->m_identity.setName(name);
}
// -----------------------------------------------------------------------------
std::uint64_t OShellRegistrar::getId(void) const
{
   return m_pImpl->m_identity.id();
}
// -----------------------------------------------------------------------------
bool OShellRegistrar::registerOpenWith(const AssociationSpec& spec)
{
   return m_pImpl->registerOpenWith(spec);
}
// -----------------------------------------------------------------------------
bool OShellRegistrar::unregisterOpenWith(const AssociationSpec& spec)
{
   return m_pImpl->unregisterOpenWith(spec);
}
// -----------------------------------------------------------------------------
bool OShellRegistrar::isOpenWithRegistered(const AssociationSpec& spec) const
{
   return m_pImpl->isOpenWithRegistered(spec);
}
// -----------------------------------------------------------------------------
bool OShellRegistrar::registerVerb(const VerbSpec& spec)
{
   return m_pImpl->registerVerb(spec);
}
// -----------------------------------------------------------------------------
bool OShellRegistrar::unregisterVerb(const VerbSpec& spec)
{
   return m_pImpl->unregisterVerb(spec);
}
// -----------------------------------------------------------------------------
bool OShellRegistrar::isVerbRegistered(const VerbSpec& spec) const
{
   return m_pImpl->isVerbRegistered(spec);
}
// -----------------------------------------------------------------------------
