#include <db/execution/execution.h>
#include <db/storage/file_manager.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
using namespace db;

#define CHECK(condition) \
    do { if(!(condition)) throw std::runtime_error(std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while(false)

#ifdef IDBS_ENGINE_FAILURE_TESTS
bool fail_dirty_data = false;
bool fail_heap_unlink = false;
bool fail_heap_close = false;
#endif

struct engine_fixture
{
    std::filesystem::path path;
    engine_options options;
    engine_fixture()
    {
        std::string pattern = (std::filesystem::temp_directory_path() / "idbs_engine_XXXXXX").string();
        char * directory = ::mkdtemp(pattern.data());
        if(!directory)
            throw std::runtime_error("mkdtemp failed");
        path = directory;
        options.data_root = path;
        options.buffer_frames = 3;
        engine::initialize(options);
    }
    ~engine_fixture()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path,ignored);
    }
};

template<class Operation>
void expect_error(error_code code,Operation operation)
{
    try
    {
        operation();
        throw std::runtime_error("expected database error");
    }
    catch(const db_error& error)
    {
        CHECK(error.code() == code);
    }
}

statement_result execute(engine& database,const std::string& sql)
{
    statement_outcome outcome = database.execute_sql(sql);
    if(const failure_info * failure = std::get_if<failure_info>(&outcome))
        throw std::runtime_error(sql + ": " + failure->message);
    return std::move(std::get<statement_result>(outcome));
}

failure_info expect_failure(engine& database,const std::string& sql,error_code code,bool fatal = false)
{
    statement_outcome outcome = database.execute_sql(sql);
    const failure_info * failure = std::get_if<failure_info>(&outcome);
    CHECK(failure && failure->code == code && failure->fatal == fatal);
    return *failure;
}

std::vector<row> query(engine& database,const std::string& sql)
{
    statement_result result = execute(database,sql);
    query_result& output = std::get<query_result>(result);
    std::vector<row> rows;
    while(std::optional<row> values = output.rows.next())
        rows.push_back(std::move(*values));
    CHECK(!output.rows.next());
    output.rows.finalize();
    return rows;
}

std::uint64_t mutate(engine& database,const std::string& sql)
{
    statement_result result = execute(database,sql);
    return std::get<affected_rows_result>(result).rows;
}

void create_items(engine& database)
{
    (void)execute(database,"CREATE DATABASE school;");
    database.use_database("school");
    (void)execute(database,"CREATE TABLE items (id INT NOT NULL, name VARCHAR(16), score FLOAT);");
}

void engine_statements_and_restart()
{
    engine_fixture fixture;
    {
        engine database(fixture.options);
        CHECK(database.state() == engine_state::ready);
        CHECK(query(database,"SHOW DATABASES;").empty());
        failure_info missing = expect_failure(database,"SHOW TABLES;",error_code::no_database);
        CHECK(missing.effect == failure_effect::unchanged && missing.completed_rows == 0);
        create_items(database);
        CHECK((query(database,"SHOW DATABASES;") == std::vector<row>{{std::string("school")}}));
        CHECK((query(database,"SHOW TABLES;") == std::vector<row>{{std::string("items")}}));
        CHECK(query(database,"SHOW INDEXES;").empty());
        statement_result description = execute(database,"DESC items;");
        CHECK(std::get<describe_result>(description).table.columns.size() == 3);
        CHECK(mutate(database,"INSERT INTO items VALUES (1,'Alice',40.0),(2,'Bob',85.0),(3,NULL,NULL);") == 3);
        CHECK((query(database,"SELECT name,id FROM items WHERE score < 60.0;") ==
            std::vector<row>{{std::string("Alice"),std::int32_t{1}}}));
        CHECK((query(database,"SELECT id FROM items LIMIT 1 OFFSET 1;") == std::vector<row>{{std::int32_t{2}}}));
        CHECK(query(database,"SELECT id FROM items LIMIT 0;").empty());
        CHECK(query(database,"SELECT id FROM items LIMIT 2 OFFSET 99;").empty());
        CHECK(mutate(database,"UPDATE items SET score = 40.0 WHERE id = 1;") == 0);
        CHECK(mutate(database,"UPDATE items SET score = 95.0 WHERE id = 1;") == 1);
        CHECK(mutate(database,"DELETE FROM items WHERE id = 99;") == 0);
        (void)execute(database,"NULL;");
        expect_failure(database,"SELECT missing FROM items;",error_code::object_not_found);
        expect_failure(database,"SELECT FROM;",error_code::syntax_error);
        expect_error(error_code::object_not_found,[&]{database.use_database("missing");});
        CHECK(database.state() == engine_state::ready);
        // Validate every input row before inserting any of a multi-row statement.
        failure_info bad = expect_failure(database,"INSERT INTO items VALUES (4,'ok',1.0),(5,'bad',1);",error_code::type_mismatch);
        CHECK(bad.completed_rows == 0 && bad.effect == failure_effect::unchanged);
        CHECK(query(database,"SELECT id FROM items;").size() == 3);
        statement_result retained = execute(database,"SELECT name FROM items WHERE id = 1;");
        database.shutdown();
        database.shutdown();
        CHECK(database.state() == engine_state::closed);
        query_result& result = std::get<query_result>(retained);
        CHECK(result.columns[0].label == "name");
        CHECK((result.rows.next() == row{std::string("Alice")}));
        result.rows.finalize();
        expect_failure(database,"SHOW DATABASES;",error_code::resource_busy,true);
        CHECK(database.state() == engine_state::closed);
        expect_error(error_code::resource_busy,[&]{database.use_database("school");});
    }
    {
        engine reopened(fixture.options);
        (void)execute(reopened,"USE school;");
        CHECK((query(reopened,"SELECT id FROM items;") == std::vector<row>{{std::int32_t{1}},
            {std::int32_t{2}},{std::int32_t{3}}}));
        CHECK(mutate(reopened,"DELETE FROM items;") == 3);
        (void)execute(reopened,"DROP TABLE items;");
        (void)execute(reopened,"DROP DATABASE school;");
        CHECK(query(reopened,"SHOW DATABASES;").empty());
        reopened.shutdown();
    }
}

void engine_subqueries_and_capabilities()
{
    engine_fixture fixture;
    engine database(fixture.options);
    create_items(database);
    (void)execute(database,"CREATE TABLE allowed (id INT);");
    (void)execute(database,"CREATE TABLE third (id INT);");
    CHECK(mutate(database,"INSERT INTO items VALUES (1,'one',1.0),(2,'two',2.0),(3,'three',3.0);") == 3);
    CHECK(mutate(database,"INSERT INTO allowed VALUES (1),(3),(NULL);") == 3);
    CHECK(mutate(database,"INSERT INTO third VALUES (3);") == 1);
    CHECK((query(database,"SELECT id FROM items WHERE id IN (SELECT id FROM allowed);") ==
        std::vector<row>{{std::int32_t{1}},{std::int32_t{3}}}));
    CHECK((query(database,"SELECT id FROM items WHERE id = (SELECT id FROM allowed WHERE allowed.id = items.id);") ==
        std::vector<row>{{std::int32_t{1}},{std::int32_t{3}}}));
    CHECK((query(database,"SELECT id FROM items WHERE id IN (SELECT id FROM allowed WHERE allowed.id IN (SELECT id FROM third WHERE third.id = items.id));") ==
        std::vector<row>{{std::int32_t{3}}}));
    expect_failure(database,"SELECT id FROM items WHERE id = (SELECT id FROM allowed);",error_code::invalid_argument);
    CHECK(database.state() == engine_state::ready);
    CHECK(mutate(database,"UPDATE items SET id = 99 WHERE id IN (SELECT id FROM allowed);") == 2);
    CHECK((query(database,"SELECT id FROM items;") == std::vector<row>{{std::int32_t{99}},
        {std::int32_t{2}},{std::int32_t{99}}}));
    CHECK(mutate(database,"DELETE FROM items WHERE id = 99;") == 2);
    expect_failure(database,"SELECT id FROM items ORDER BY id;",error_code::feature_unsupported);
    expect_failure(database,"SELECT COUNT(*) FROM items;",error_code::feature_unsupported);
    expect_failure(database,"SELECT id FROM items GROUP BY id;",error_code::feature_unsupported);
    expect_failure(database,"SELECT items.id FROM items,allowed;",error_code::feature_unsupported);
    expect_failure(database,"ALTER TABLE items ADD INDEX (id);",error_code::feature_unsupported);
    expect_failure(database,"LOAD DATA INFILE 'missing.csv' INTO TABLE items FIELDS TERMINATED BY ',';",error_code::feature_unsupported);
    expect_failure(database,"CREATE TABLE keyed (id INT, PRIMARY KEY (id));",error_code::feature_unsupported);
    // Unsupported nested plans are rejected even when the outer input is empty.
    CHECK(mutate(database,"DELETE FROM items;") == 1);
    expect_failure(database,"SELECT id FROM items WHERE id IN (SELECT id FROM allowed ORDER BY id);",error_code::feature_unsupported);
    CHECK(database.state() == engine_state::ready);
    database.shutdown();
}

void engine_budget_failures()
{
    engine_fixture fixture;
    fixture.options.rid_buffer.memory_limit_bytes = 0;
    {
        engine database(fixture.options);
        create_items(database);
        CHECK(mutate(database,"INSERT INTO items VALUES (1,'one',1.0),(2,'two',2.0);") == 2);
        failure_info failure = expect_failure(database,"DELETE FROM items;",error_code::resource_limit);
        CHECK(failure.effect == failure_effect::unchanged && failure.completed_rows == 0);
        expect_failure(database,"UPDATE items SET id = 9 WHERE id = 1;",error_code::resource_limit);
        CHECK((query(database,"SELECT id FROM items;") == std::vector<row>{{std::int32_t{1}},{std::int32_t{2}}}));
        CHECK(mutate(database,"DELETE FROM items WHERE id = 99;") == 0);
        database.shutdown();
    }
    fixture.options.result_buffer.memory_limit_bytes = 0;
    {
        engine database(fixture.options);
        database.use_database("school");
        failure_info failure = expect_failure(database,"SELECT id FROM items;",error_code::resource_limit);
        CHECK(failure.effect == failure_effect::unchanged && database.state() == engine_state::ready);
        database.shutdown(); // Failed result preparation retained no table leases.
    }
}

void engine_lock_and_initialization()
{
    engine_fixture fixture;
    {
        engine database(fixture.options);
        expect_error(error_code::resource_busy,[&]{engine second(fixture.options);});
        expect_error(error_code::resource_busy,[&]{engine::initialize(fixture.options);});
        std::filesystem::create_directory_symlink(fixture.path,fixture.path / "alias");
        engine_options alias = fixture.options;
        alias.data_root /= "alias";
        expect_error(error_code::resource_busy,[&]{engine second(alias);});
        pid_t child = ::fork();
        CHECK(child >= 0);
        if(child == 0)
        {
            try { engine second(fixture.options); }
            catch(const db_error& error) { ::_exit(error.code() == error_code::resource_busy ? 0 : 2); }
            catch(...) { ::_exit(3); }
            ::_exit(4);
        }
        int status = 0;
        CHECK(::waitpid(child,&status,0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        create_items(database);
        (void)mutate(database,"INSERT INTO items VALUES (1,'one',1.0);");
    } // Destruction releases the lock and flushes through explicit shutdown.
    std::filesystem::path unrelated = fixture.path / "databases/1/tables/notes.txt";
    { std::ofstream file(unrelated); file << "keep me"; }
    { std::ofstream file(fixture.path / "personal.txt"); file << "keep me too"; }
    engine::initialize(fixture.options);
    CHECK(std::filesystem::exists(unrelated) && std::filesystem::exists(fixture.path / "personal.txt"));
    CHECK(!std::filesystem::exists(fixture.path / "databases/1/catalog.json"));
    {
        engine reset(fixture.options);
        CHECK(query(reset,"SHOW DATABASES;").empty());
        (void)execute(reset,"CREATE DATABASE fresh;"); // Retained unknown directories do not collide with reused IDs.
        reset.shutdown();
    }
    engine_options missing = fixture.options;
    missing.data_root /= "missing";
    expect_error(error_code::object_not_found,[&]{engine database(missing);});
    CHECK(!std::filesystem::exists(missing.data_root));
    std::filesystem::create_directories(missing.data_root);
    { std::ofstream file(missing.data_root / "unrelated"); file << "keep"; }
    expect_error(error_code::invalid_argument,[&]{engine::initialize(missing);});
    CHECK(std::filesystem::exists(missing.data_root / "unrelated"));
    engine_options unsafe = fixture.options;
    unsafe.data_root = "/";
    expect_error(error_code::invalid_argument,[&]{engine::initialize(unsafe);});
    unsafe = fixture.options;
    unsafe.buffer_frames = 1;
    expect_error(error_code::invalid_argument,[&]{engine database(unsafe);});
}

void engine_invalid_catalog_and_lock()
{
    engine_fixture fixture;
    {
        engine database(fixture.options);
        create_items(database);
        (void)execute(database,"CREATE DATABASE other;");
        CHECK(mutate(database,"INSERT INTO items VALUES (1,'saved',1.0);") == 1);
        database.shutdown();
    }
    std::filesystem::path catalog = fixture.path / "databases/2/catalog.json";
    std::ifstream input(catalog);
    std::string original((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
    input.close();
    { std::ofstream output(catalog); output << "{"; }
    bool refused = false;
    try { engine::initialize(fixture.options); }
    catch(const std::exception&) { refused = true; }
    CHECK(refused);
    // Reset validates every catalog before removing the first database.
    CHECK(std::filesystem::exists(fixture.path / "databases/1/catalog.json"));
    { std::ofstream output(catalog); output << original; }
    {
        engine database(fixture.options); // Failed initialization released its lock.
        database.use_database("school");
        CHECK((query(database,"SELECT id FROM items;") == std::vector<row>{{std::int32_t{1}}}));
        database.shutdown();
    }
    std::filesystem::path target = fixture.path / "unrelated.txt";
    { std::ofstream output(target); output << "keep"; }
    std::filesystem::remove(fixture.path / ".idbs.lock");
    std::filesystem::create_symlink(target,fixture.path / ".idbs.lock");
    expect_error(error_code::io_error,[&]{engine database(fixture.options);});
    CHECK(std::filesystem::file_size(target) == 4);
}

#ifdef IDBS_ENGINE_FAILURE_TESTS
void engine_write_and_cleanup_failures()
{
    engine_fixture fixture;
    fixture.options.buffer_frames = 2;
    {
        engine database(fixture.options);
        (void)execute(database,"CREATE DATABASE school;");
        database.use_database("school");
        (void)execute(database,"CREATE TABLE large (id INT, text VARCHAR(6000));");
        fail_dirty_data = true;
        failure_info failure = expect_failure(database,"INSERT INTO large VALUES (1,'one'),(2,'two');",error_code::io_error,true);
        fail_dirty_data = false;
        CHECK(failure.completed_rows == 1 && failure.effect == failure_effect::unknown);
        CHECK(database.state() == engine_state::poisoned);
        expect_failure(database,"SHOW DATABASES;",error_code::resource_busy,true);
        database.shutdown();
    }
    {
        engine database(fixture.options);
        database.use_database("school");
        CHECK((query(database,"SELECT id FROM large;") == std::vector<row>{{std::int32_t{1}}}));
        fail_heap_unlink = true;
        failure_info failure = expect_failure(database,"DROP TABLE large;",error_code::io_error,true);
        fail_heap_unlink = false;
        CHECK(failure.effect == failure_effect::metadata_published && failure.completed_rows == 0);
        CHECK(database.state() == engine_state::poisoned);
        database.shutdown();
    }
    {
        engine database(fixture.options);
        database.use_database("school");
        CHECK(query(database,"SHOW TABLES;").empty());
        (void)execute(database,"CREATE TABLE small (id INT);");
        CHECK(mutate(database,"INSERT INTO small VALUES (1);") == 1);
        fail_heap_close = true;
        expect_error(error_code::io_error,[&]{database.shutdown();});
        fail_heap_close = false;
        CHECK(database.state() == engine_state::poisoned);
        expect_error(error_code::resource_busy,[&]{engine second(fixture.options);});
        database.shutdown();
        CHECK(database.state() == engine_state::closed);
    }
}
#endif

} // namespace

#ifdef IDBS_ENGINE_FAILURE_TESTS
extern "C" ssize_t __real_pwrite(int,const void *,size_t,off_t);
extern "C" int __real_unlink(const char *);
extern "C" int __real_close(int);

extern "C" ssize_t __wrap_pwrite(int fd,const void * data,size_t size,off_t offset)
{
    if(fail_dirty_data && offset >= static_cast<off_t>(db::first_record_data_page * db::page_size))
    {
        const unsigned char * bytes = static_cast<const unsigned char *>(data);
        for(size_t i = 0;i < size;++i)
            if(bytes[i] != 0)
            {
                errno = EIO;
                return -1;
            }
    }
    return __real_pwrite(fd,data,size,offset);
}
extern "C" int __wrap_unlink(const char * path)
{
    if(fail_heap_unlink && std::strstr(path,".heap"))
    {
        errno = EIO;
        return -1;
    }
    return __real_unlink(path);
}
extern "C" int __wrap_close(int fd)
{
    if(fail_heap_close)
    {
        char name[64];
        char path[4096];
        std::snprintf(name,sizeof(name),"/proc/self/fd/%d",fd);
        ssize_t count = ::readlink(name,path,sizeof(path) - 1);
        if(count >= 0)
        {
            path[count] = '\0';
            if(std::strstr(path,".heap"))
            {
                fail_heap_close = false;
                int result = __real_close(fd);
                if(result != 0)
                    return result;
                errno = EIO;
                return -1;
            }
        }
    }
    return __real_close(fd);
}
#endif

int main()
{
    try
    {
        engine_statements_and_restart();
        engine_subqueries_and_capabilities();
        engine_budget_failures();
        engine_lock_and_initialization();
        engine_invalid_catalog_and_lock();
#ifdef IDBS_ENGINE_FAILURE_TESTS
        engine_write_and_cleanup_failures();
#endif
        std::cout << "engine tests passed\n";
        return 0;
    }
    catch(const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
