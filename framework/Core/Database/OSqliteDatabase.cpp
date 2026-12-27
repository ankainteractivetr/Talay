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
#include "OSqliteDatabase.hpp"
#include "framework/Core/Object/ObjectIdentity.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

using namespace anka::Core::Database;
using anka::Core::Object::ObjectIdentity;


// The slice of the SQLite C surface this adapter uses, declared by hand because
// Windows ships winsqlite3.dll without a header. Everything stays file-local:
// no SQLite name leaks past this translation unit.
namespace
{
   struct sqlite3;
   struct sqlite3_stmt;

   constexpr int k_sqliteOk   {0};
   constexpr int k_sqliteRow  {100};
   constexpr int k_sqliteDone {101};

   // SQLITE_TRANSIENT: tells SQLite to take its own copy of bound text.
   using TextDestructor = void (*)(void*);
   const TextDestructor k_copyText {reinterpret_cast<TextDestructor>(static_cast<std::intptr_t>(-1))};

   using OpenFn        = int (*)(const void* fileNameUtf16, sqlite3** database);
   using CloseFn       = int (*)(sqlite3* database);
   using PrepareFn     = int (*)(sqlite3* database, const void* sqlUtf16, int bytes,
                                 sqlite3_stmt** statement, const void** tail);
   using StepFn        = int (*)(sqlite3_stmt* statement);
   using FinalizeFn    = int (*)(sqlite3_stmt* statement);
   using BindTextFn    = int (*)(sqlite3_stmt* statement, int index, const void* textUtf16,
                                 int bytes, TextDestructor destructor);
   using BindInt64Fn   = int (*)(sqlite3_stmt* statement, int index, long long value);
   using ColumnTextFn  = const void* (*)(sqlite3_stmt* statement, int column);
   using ColumnInt64Fn = long long (*)(sqlite3_stmt* statement, int column);
   using LastRowIdFn   = long long (*)(sqlite3* database);

   struct SqliteApi
   {
      OpenFn        open16       {nullptr};
      CloseFn       close        {nullptr};
      PrepareFn     prepare16    {nullptr};
      StepFn        step         {nullptr};
      FinalizeFn    finalize     {nullptr};
      BindTextFn    bindText16   {nullptr};
      BindInt64Fn   bindInt64    {nullptr};
      ColumnTextFn  columnText16 {nullptr};
      ColumnInt64Fn columnInt64  {nullptr};
      LastRowIdFn   lastRowId    {nullptr};

      bool complete(void) const
      {
         return open16 && close && prepare16 && step && finalize
             && bindText16 && bindInt64 && columnText16 && columnInt64 && lastRowId;
      }
   };

   template <typename Function>
   Function procedure(HMODULE module, const char* name)
   {
      return reinterpret_cast<Function>(GetProcAddress(module, name));
   }

   void loadConnectionApi(HMODULE module, SqliteApi& api)
   {
      api.open16    = procedure<OpenFn>(module, "sqlite3_open16");
      api.close     = procedure<CloseFn>(module, "sqlite3_close");
      api.prepare16 = procedure<PrepareFn>(module, "sqlite3_prepare16_v2");
      api.lastRowId = procedure<LastRowIdFn>(module, "sqlite3_last_insert_rowid");
   }

   void loadStatementApi(HMODULE module, SqliteApi& api)
   {
      api.step         = procedure<StepFn>(module, "sqlite3_step");
      api.finalize     = procedure<FinalizeFn>(module, "sqlite3_finalize");
      api.bindText16   = procedure<BindTextFn>(module, "sqlite3_bind_text16");
      api.bindInt64    = procedure<BindInt64Fn>(module, "sqlite3_bind_int64");
      api.columnText16 = procedure<ColumnTextFn>(module, "sqlite3_column_text16");
      api.columnInt64  = procedure<ColumnInt64Fn>(module, "sqlite3_column_int64");
   }

   SqliteApi loadApi(HMODULE module)
   {
      SqliteApi api {};
      loadConnectionApi(module, api);
      loadStatementApi(module, api);
      return api;
   }

   // A module, connection and statement form one shared RAII ownership chain.
   // Statements can therefore finish safely after the database facade closes.
   struct ModuleDeleter
   {
      void operator()(HMODULE module) const noexcept
      {
         if (module)
            FreeLibrary(module);
      }
   };

   using ModuleHandle = std::unique_ptr<std::remove_pointer_t<HMODULE>, ModuleDeleter>;

   class SqliteLibrary final
   {
      public:

         SqliteLibrary() = default;

         static std::shared_ptr<SqliteLibrary> load()
         {
            auto library {std::make_shared<SqliteLibrary>()};
            return library->loadSystemModule() ? library : std::shared_ptr<SqliteLibrary> {};
         }

         const SqliteApi& api() const noexcept
         {
            return m_api;
         }

      private:

         bool loadSystemModule()
         {
            m_module.reset(LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
            if (!m_module)
               return false;

            m_api = loadApi(m_module.get());
            return m_api.complete();
         }

         ModuleHandle m_module {nullptr};
         SqliteApi     m_api {};
   };

   class SqliteConnection final
   {
      public:

         explicit SqliteConnection(std::shared_ptr<SqliteLibrary> library) :
            m_library {std::move(library)}
         {}

         static std::shared_ptr<SqliteConnection> open(
            std::shared_ptr<SqliteLibrary> library, const std::wstring& databasePath)
         {
            auto connection {std::make_shared<SqliteConnection>(std::move(library))};
            return connection->openPath(databasePath)
               ? connection : std::shared_ptr<SqliteConnection> {};
         }

         ~SqliteConnection() noexcept
         {
            if (m_database)
               m_library->api().close(m_database);
         }

         const SqliteApi& api() const noexcept
         {
            return m_library->api();
         }

         sqlite3* database() const noexcept
         {
            return m_database;
         }

      private:

         bool openPath(const std::wstring& databasePath)
         {
            const int result {api().open16(databasePath.c_str(), &m_database)};
            return result == k_sqliteOk && m_database;
         }

         std::shared_ptr<SqliteLibrary> m_library;
         sqlite3*                      m_database {nullptr};
   };

   struct StatementDeleter
   {
      const SqliteApi* api {nullptr};

      void operator()(sqlite3_stmt* statement) const noexcept
      {
         if (statement && api)
            api->finalize(statement);
      }
   };

   using StatementHandle = std::unique_ptr<sqlite3_stmt, StatementDeleter>;

   StatementHandle ownStatement(
      const std::shared_ptr<SqliteConnection>& connection, sqlite3_stmt* statement) noexcept
   {
      return StatementHandle {statement, StatementDeleter {&connection->api()}};
   }

   void discardStatement(
      const std::shared_ptr<SqliteConnection>& connection, sqlite3_stmt* statement) noexcept
   {
      ownStatement(connection, statement).reset();
   }

   class OSqliteStatement final : public IStatement
   {
      public:

         OSqliteStatement(std::shared_ptr<SqliteConnection> connection,
                          StatementHandle statement) :
            m_connection {std::move(connection)},
            m_statement  {std::move(statement)}
         {}

         OSqliteStatement(const OSqliteStatement& statement) = delete;
         OSqliteStatement& operator=(const OSqliteStatement& statement) = delete;

         ~OSqliteStatement() noexcept override = default;

         bool bindText(int index, const std::wstring& text) override
         {
            return api().bindText16(raw(), index, text.c_str(), -1, k_copyText) == k_sqliteOk;
         }

         bool bindInt64(int index, std::int64_t value) override
         {
            return api().bindInt64(raw(), index, value) == k_sqliteOk;
         }

         StepResult step(void) override
         {
            const int result {api().step(raw())};

            if (result == k_sqliteRow)
               return StepResult::Row;

            return (result == k_sqliteDone) ? StepResult::Done : StepResult::Error;
         }

         std::wstring columnText(int column) const override
         {
            const auto* text = static_cast<const wchar_t*>(api().columnText16(raw(), column));
            return text ? text : L"";
         }

         std::int64_t columnInt64(int column) const override
         {
            return api().columnInt64(raw(), column);
         }

      private:

         const SqliteApi& api() const noexcept
         {
            return m_connection->api();
         }

         sqlite3_stmt* raw() const noexcept
         {
            return m_statement.get();
         }

         std::shared_ptr<SqliteConnection> m_connection;
         StatementHandle                  m_statement;
   };

   sqlite3_stmt* prepareRaw(const std::shared_ptr<SqliteConnection>& connection, const std::wstring& sql)
   {
      sqlite3_stmt* statement {nullptr};
      const int result {connection->api().prepare16(
         connection->database(), sql.c_str(), -1, &statement, nullptr)};
      if (result == k_sqliteOk)
         return statement;

      discardStatement(connection, statement);
      return nullptr;
   }

   bool rejectPrepared(const std::shared_ptr<SqliteConnection>& connection,
                       sqlite3_stmt*& statement) noexcept
   {
      discardStatement(connection, statement);
      statement = nullptr;
      return false;
   }

   bool prepareNext(const std::shared_ptr<SqliteConnection>& connection, const void*& cursor, sqlite3_stmt*& statement)
   {
      const void* tail {nullptr};
      const int result {connection->api().prepare16(
         connection->database(), cursor, -1, &statement, &tail)};
      if (result != k_sqliteOk)
         return rejectPrepared(connection, statement);

      cursor = tail;
      return true;
   }

   bool executePrepared(const std::shared_ptr<SqliteConnection>& connection,
                        sqlite3_stmt* statement)
   {
      auto owned {ownStatement(connection, statement)};
      OSqliteStatement prepared {connection, std::move(owned)};
      return prepared.step() != StepResult::Error;
   }

   std::unique_ptr<IStatement> makeStatement(
      const std::shared_ptr<SqliteConnection>& connection, sqlite3_stmt* statement)
   {
      auto owned {ownStatement(connection, statement)};
      return std::make_unique<OSqliteStatement>(connection, std::move(owned));
   }
}


// -----------------------------------------------------------------------------
// OSqliteDatabase::Impl Definition
// -----------------------------------------------------------------------------
struct OSqliteDatabase::Impl
{
   ObjectIdentity m_identity {L"SqliteDatabaseObject"};

   std::shared_ptr<SqliteLibrary>    m_library;
   std::shared_ptr<SqliteConnection> m_connection;

   void close(void)
   {
      m_connection.reset();
   }

   std::shared_ptr<SqliteLibrary> loadLibrary()
   {
      if (!m_library)
         m_library = SqliteLibrary::load();

      return m_library;
   }

   bool open(const std::wstring& databasePath)
   {
      close();

      const auto library {loadLibrary()};
      if (!library)
         return false;

      m_connection = SqliteConnection::open(library, databasePath);
      return static_cast<bool>(m_connection);
   }

   std::unique_ptr<IStatement> prepare(const std::wstring& sql)
   {
      const auto connection {m_connection};
      if (!connection)
         return nullptr;

      sqlite3_stmt* raw {prepareRaw(connection, sql)};
      if (!raw)
         return nullptr;

      return makeStatement(connection, raw);
   }

   bool execute(const std::wstring& sql)
   {
      const auto statement = prepare(sql);
      return statement && statement->step() == StepResult::Done;
   }

   // One statement starting at 'cursor': prepare it, run it to its first
   // result, and advance 'cursor' past it. Trailing whitespace after the last
   // ';' prepares to a null statement — reported as a clean end via
   // 'finished', not as an error.
   bool runStatementAt(const std::shared_ptr<SqliteConnection>& connection,
                       const void*& cursor, bool& finished)
   {
      sqlite3_stmt* raw {nullptr};
      if (!prepareNext(connection, cursor, raw))
         return false;

      finished = (raw == nullptr);
      return finished || executePrepared(connection, raw);
   }

   bool replay(const std::shared_ptr<SqliteConnection>& connection, const void* cursor)
   {
      bool finished {false};
      while (!finished && runStatementAt(connection, cursor, finished)) {}
      return finished;
   }

   bool runScript(const std::wstring& script)
   {
      const auto connection {m_connection};
      if (!connection)
         return false;

      return replay(connection, script.c_str());
   }

   std::int64_t lastInsertId(void) const
   {
      return m_connection ? m_connection->api().lastRowId(m_connection->database()) : 0;
   }
};

// -----------------------------------------------------------------------------
// OSqliteDatabase Implementation
// -----------------------------------------------------------------------------
OSqliteDatabase::OSqliteDatabase() :
   m_pImpl {std::make_unique<Impl>()}
{}
// -----------------------------------------------------------------------------
OSqliteDatabase::~OSqliteDatabase() noexcept = default;
// -----------------------------------------------------------------------------
const std::wstring& OSqliteDatabase::getName(void) const
{
   return m_pImpl->m_identity.name();
}
// -----------------------------------------------------------------------------
void OSqliteDatabase::setName(const std::wstring& name)
{
   m_pImpl->m_identity.setName(name);
}
// -----------------------------------------------------------------------------
std::uint64_t OSqliteDatabase::getId(void) const
{
   return m_pImpl->m_identity.id();
}
// -----------------------------------------------------------------------------
bool OSqliteDatabase::open(const std::wstring& databasePath)
{
   return m_pImpl->open(databasePath);
}
// -----------------------------------------------------------------------------
void OSqliteDatabase::close(void)
{
   m_pImpl->close();
}
// -----------------------------------------------------------------------------
bool OSqliteDatabase::execute(const std::wstring& sql)
{
   return m_pImpl->execute(sql);
}
// -----------------------------------------------------------------------------
bool OSqliteDatabase::runScript(const std::wstring& script)
{
   return m_pImpl->runScript(script);
}
// -----------------------------------------------------------------------------
std::unique_ptr<IStatement> OSqliteDatabase::prepare(const std::wstring& sql)
{
   return m_pImpl->prepare(sql);
}
// -----------------------------------------------------------------------------
std::int64_t OSqliteDatabase::lastInsertId(void) const
{
   return m_pImpl->lastInsertId();
}
// -----------------------------------------------------------------------------
