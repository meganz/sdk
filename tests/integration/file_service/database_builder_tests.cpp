#include <gtest/gtest.h>
#include <mega/common/database.h>
#include <mega/common/query.h>
#include <mega/common/subsystem_logger.h>
#include <mega/file_service/database_builder.h>
#include <mega/localpath.h>

#include <cstdint>
#include <filesystem>
#include <limits>

namespace mega
{
namespace file_service
{
namespace testing
{

using common::Database;
using common::SubsystemLogger;
using ::mega::file_service::DatabaseBuilder;

SubsystemLogger& logger()
{
    static SubsystemLogger logger("FileServiceDatabaseBuilderTest");

    return logger;
}

TEST(FileServiceDatabaseBuilder, CreateAndDowngrade)
{
    Database database(logger(),
                      mega::LocalPath::fromRelativePath("file_service_create_and_downgrade.db"));

    // Create
    ASSERT_NO_THROW(DatabaseBuilder(database).build());

    // Downgrade
    ASSERT_NO_THROW(DatabaseBuilder(database).downgrade(0));

    // Upgrade
    ASSERT_NO_THROW(DatabaseBuilder(database).upgrade(std::numeric_limits<std::size_t>::max()));
}

// What schema version is the database currently at?
static std::uint64_t currentVersion(Database& database)
{
    auto query = database.query();

    query = "select max(version) as version from version";

    query.execute();

    return query.field("version").get<std::uint64_t>();
}

// Migrations must carry existing files across in both directions.
//
// CreateAndDowngrade runs every migration on an empty database, which proves
// the SQL executes but not that a table rebuild copies its rows correctly or
// that columns added by a migration take the intended default.
TEST(FileServiceDatabaseBuilder, MigrationsPreserveFiles)
{
    // Start from a clean slate so rows from earlier runs don't accumulate.
    const auto path = "file_service_migrations_preserve_files.db";

    std::filesystem::remove(path);

    Database database(logger(), mega::LocalPath::fromRelativePath(path));

    // Build the latest schema.
    ASSERT_NO_THROW(DatabaseBuilder(database).build());

    const auto latest = currentVersion(database);
    ASSERT_GT(latest, 1u);

    // Add a file using the latest schema, marking its content as verified.
    //
    // Each query lives in its own scope so its statement is finalized before
    // a migration alters the table it references.
    {
        auto query = database.query();

        query = "insert into files ( "
                "  accessed, allocated_size, dirty, handle, id, modified, removed, reported_size, "
                "  size, verified "
                ") values (0, 0, 0, 1, 1, 0, 0, 0, 0, 1)";

        query.execute();
    }

    // Stepping all the way back to the first version must keep the file.
    ASSERT_NO_THROW(DatabaseBuilder(database).downgrade(1));

    {
        auto query = database.query();

        query = "select count(*) as count from files";

        ASSERT_TRUE(query.execute());
        EXPECT_EQ(query.field("count").get<std::uint64_t>(), 1u);
    }

    // Stepping forward again must keep the file and apply each migration's
    // defaults. Update the assertions below when a new migration adds
    // columns: a file that predates the verified column must never be
    // trusted, so it comes back unverified.
    ASSERT_NO_THROW(DatabaseBuilder(database).upgrade(latest));

    {
        auto query = database.query();

        query = "select count(*) as count from files";

        ASSERT_TRUE(query.execute());
        EXPECT_EQ(query.field("count").get<std::uint64_t>(), 1u);
    }

    {
        auto query = database.query();

        query = "select verified from files where id = 1";

        ASSERT_TRUE(query.execute());
        EXPECT_FALSE(query.field("verified").get<bool>());
    }
}

} // testing
} // file_service
} // mega
