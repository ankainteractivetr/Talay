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
#include "OSqliteRecentFilesStore.hpp"
#include "RecentFilesSchema.hpp"
#include "framework/Core/Object/ObjectIdentity.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace anka::Core::RecentFiles;
using anka::Core::Database::IDatabase;
using anka::Core::Database::IStatement;
using anka::Core::Database::StepResult;
using anka::Core::Object::ObjectIdentity;


// The store's whole SQL vocabulary. The DDL lives in RecentFilesSchema.hpp;
// the row statements are the store's own. Recency = id order: see the schema
// header for why no timestamp comparison ever happens.
namespace
{
   constexpr const wchar_t* k_selectAllSql =
      L"SELECT file_path, opened_utc FROM recent_file ORDER BY id DESC";

   constexpr const wchar_t* k_upsertSql =
      L"INSERT OR REPLACE INTO recent_file (file_path, opened_utc) VALUES (?, ?)";

   constexpr const wchar_t* k_deleteByPathSql =
      L"DELETE FROM recent_file WHERE file_path = ?";

   constexpr const wchar_t* k_trimSql =
      L"DELETE FROM recent_file WHERE id NOT IN"
      L" (SELECT id FROM recent_file ORDER BY id DESC LIMIT ?)";
}


// -----------------------------------------------------------------------------
// OSqliteRecentFilesStore::Impl Definition
// -----------------------------------------------------------------------------
struct OSqliteRecentFilesStore::Impl
{
   ObjectIdentity m_identity {L"SqliteRecentFilesStoreObject"};

   std::unique_ptr<IDatabase> m_database;

   explicit Impl(std::unique_ptr<IDatabase> database) :
      m_database {std::move(database)}
   {}

   std::unique_ptr<IStatement> prepare(const wchar_t* sql)
   {
      return m_database ? m_database->prepare(sql) : nullptr;
   }

   bool open(const std::wstring& databasePath)
   {
      if (!m_database || !m_database->open(databasePath))
         return false;

      if (m_database->execute(Schema::k_createTableSql))
         return true;

      m_database->close();
      return false;
   }

   std::vector<RecentFile> loadAll(void)
   {
      const auto statement = prepare(k_selectAllSql);
      if (!statement)
         return {};

      std::vector<RecentFile> files;
      StepResult result {StepResult::Error};
      while ((result = statement->step()) == StepResult::Row)
         files.push_back(readFile(*statement));

      return result == StepResult::Done ? std::move(files) : std::vector<RecentFile> {};
   }

   RecentFile readFile(const IStatement& statement)
   {
      return {.filePath  = statement.columnText(0),
              .openedUtc = statement.columnInt64(1)};
   }

   // SQLite's REPLACE is one atomic statement. It removes the conflicting row
   // and inserts a fresh id, which moves the path to the newest-first front.
   bool touch(const RecentFile& file)
   {
      const auto statement = prepare(k_upsertSql);
      return statement
          && statement->bindText(1, file.filePath)
          && statement->bindInt64(2, file.openedUtc)
          && statement->step() == StepResult::Done;
   }

   bool removeByPath(const std::wstring& filePath)
   {
      const auto statement = prepare(k_deleteByPathSql);
      return statement
          && statement->bindText(1, filePath)
          && statement->step() == StepResult::Done;
   }

   bool trim(std::size_t capacity)
   {
      if (!std::in_range<std::int64_t>(capacity))
         return false;

      const auto statement = prepare(k_trimSql);
      return statement
          && statement->bindInt64(1, static_cast<std::int64_t>(capacity))
          && statement->step() == StepResult::Done;
   }
};

// -----------------------------------------------------------------------------
// OSqliteRecentFilesStore Implementation
// -----------------------------------------------------------------------------
OSqliteRecentFilesStore::OSqliteRecentFilesStore(std::unique_ptr<IDatabase> database) :
   m_pImpl {std::make_unique<Impl>(std::move(database))}
{}
// -----------------------------------------------------------------------------
OSqliteRecentFilesStore::~OSqliteRecentFilesStore() noexcept = default;
// -----------------------------------------------------------------------------
const std::wstring& OSqliteRecentFilesStore::getName(void) const
{
   return m_pImpl->m_identity.name();
}
// -----------------------------------------------------------------------------
void OSqliteRecentFilesStore::setName(const std::wstring& name)
{
   m_pImpl->m_identity.setName(name);
}
// -----------------------------------------------------------------------------
std::uint64_t OSqliteRecentFilesStore::getId(void) const
{
   return m_pImpl->m_identity.id();
}
// -----------------------------------------------------------------------------
bool OSqliteRecentFilesStore::open(const std::wstring& databasePath)
{
   return m_pImpl->open(databasePath);
}
// -----------------------------------------------------------------------------
std::vector<RecentFile> OSqliteRecentFilesStore::loadAll(void)
{
   return m_pImpl->loadAll();
}
// -----------------------------------------------------------------------------
bool OSqliteRecentFilesStore::touch(const RecentFile& file)
{
   return m_pImpl->touch(file);
}
// -----------------------------------------------------------------------------
bool OSqliteRecentFilesStore::removeByPath(const std::wstring& filePath)
{
   return m_pImpl->removeByPath(filePath);
}
// -----------------------------------------------------------------------------
bool OSqliteRecentFilesStore::trim(std::size_t capacity)
{
   return m_pImpl->trim(capacity);
}
// -----------------------------------------------------------------------------
