#include <gtest/gtest.h>
#include <mega/common/database.h>
#include <mega/common/query.h>
#include <mega/fuse/common/database_builder.h>
#include <mega/fuse/common/logger.h>
#include <mega/localpath.h>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>

namespace mega
{
namespace fuse
{
namespace testing
{

using common::Database;

// Where a fresh database should live, discarding anything left by earlier runs.
static LocalPath freshDatabasePath(const char* path)
{
    std::filesystem::remove(path);

    return LocalPath::fromRelativePath(path);
}

TEST(FUSEDatabaseBuilder, CreateAndDowngrade)
{
    Database database(logger(), freshDatabasePath("fuse_create_and_downgrade.db"));

    // Create.
    ASSERT_NO_THROW(DatabaseBuilder(database).build());

    // Downgrade.
    ASSERT_NO_THROW(DatabaseBuilder(database).downgrade(0));

    // Upgrade.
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

// Migrations must carry existing mounts across in both directions.
//
// CreateAndDowngrade runs every migration on an empty database, which proves
// the SQL executes but not that a table rebuild copies its rows correctly or
// that columns added by a migration take the intended default.
TEST(FUSEDatabaseBuilder, MigrationsPreserveMounts)
{
    Database database(logger(), freshDatabasePath("fuse_migrations_preserve_mounts.db"));

    // Build the latest schema.
    ASSERT_NO_THROW(DatabaseBuilder(database).build());

    const auto latest = currentVersion(database);
    ASSERT_GT(latest, 1u);

    // Add a mount using the latest schema, in integrity mode.
    //
    // Each query lives in its own scope so its statement is finalized before
    // a migration alters the table it references.
    {
        auto query = database.query();

        query = "insert into mounts ( "
                "  enable_at_startup, id, integrity_mode, name, path, persistent, read_only "
                ") values (1, 1, 1, 's', '/tmp/s', 1, 0)";

        query.execute();
    }

    // Stepping all the way back to the first version must keep the mount.
    ASSERT_NO_THROW(DatabaseBuilder(database).downgrade(1));

    {
        auto query = database.query();

        query = "select * from mounts";

        ASSERT_TRUE(query.execute());
        EXPECT_EQ(query.field("name").get<std::string>(), "s");
        EXPECT_TRUE(query.field("enable_at_startup").get<bool>());
    }

    // Stepping forward again must keep the mount and apply each migration's
    // defaults. Update the assertion below when a new migration adds
    // columns: a mount that predates the integrity_mode column is not in
    // integrity mode, as it never was.
    ASSERT_NO_THROW(DatabaseBuilder(database).upgrade(latest));

    {
        auto query = database.query();

        query = "select integrity_mode, name from mounts";

        ASSERT_TRUE(query.execute());
        EXPECT_FALSE(query.field("integrity_mode").get<bool>());
        EXPECT_EQ(query.field("name").get<std::string>(), "s");
    }
}

} // testing
} // fuse
} // mega
