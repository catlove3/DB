#include <db/execution/execution.h>
#include <db/common/bloom_filter.h>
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
    CHECK((query(database,"SELECT id FROM items ORDER BY id;") == std::vector<row>{{std::int32_t{2}}}));
    CHECK((query(database,"SELECT COUNT(*) FROM items;") == std::vector<row>{{std::int32_t{1}}}));
    CHECK((query(database,"SELECT id FROM items GROUP BY id;") == std::vector<row>{{std::int32_t{2}}}));
    CHECK((query(database,"SELECT items.id FROM items,allowed;").size() == 3));
    (void)execute(database,"ALTER TABLE items ADD INDEX (id);");
    (void)execute(database,"CREATE TABLE keyed (id INT, PRIMARY KEY (id));");
    CHECK(mutate(database,"INSERT INTO keyed VALUES (1),(2);") == 2);
    expect_failure(database,"INSERT INTO keyed VALUES (1);",error_code::duplicate_key);
    CHECK(mutate(database,"DELETE FROM items;") == 1);
    CHECK(query(database,"SELECT id FROM items WHERE id IN (SELECT id FROM allowed ORDER BY id);").empty());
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

void engine_constraints_date_import_and_spill()
{
    engine_fixture fixture;
    // 1. Constraints: composite PK/FK, self-ref FK, UNIQUE, ADD/DROP PK nullable restoration, DATE.
    {
        engine database(fixture.options);
        (void)execute(database,"CREATE DATABASE full;");
        (void)execute(database,"USE full;");
        (void)execute(database,"CREATE TABLE dept (id INT, name VARCHAR(16), PRIMARY KEY (id));");
        (void)execute(database,
            "CREATE TABLE emp (id INT, dept_id INT, mgr_id INT, email VARCHAR(24), hired DATE, "
            "PRIMARY KEY (id), "
            "FOREIGN KEY fk_dept(dept_id) REFERENCES dept(id), "
            "FOREIGN KEY fk_mgr(mgr_id) REFERENCES emp(id));");
        (void)execute(database,"ALTER TABLE emp ADD UNIQUE uq_email(email);");

        CHECK(mutate(database,"INSERT INTO dept VALUES (1,'eng'),(2,'ops');") == 2);
        // Self-referencing row referencing itself on insert succeeds!
        CHECK(mutate(database,"INSERT INTO emp VALUES (10,1,10,'a@x','2020-02-29');") == 1);
        CHECK(mutate(database,"INSERT INTO emp VALUES (11,1,10,'b@x','2023-02-28');") == 1);
        CHECK(mutate(database,"INSERT INTO emp VALUES (12,NULL,NULL,NULL,'2000-02-29');") == 1);
        // Duplicate NULL in UNIQUE index is allowed under skip_nulls.
        CHECK(mutate(database,"INSERT INTO emp VALUES (13,NULL,NULL,NULL,'2400-02-29');") == 1);

        // Invalid dates & constraints rejected without mutating rows.
        expect_failure(database,"INSERT INTO emp VALUES (14,1,NULL,'c@x','2023-02-29');",error_code::value_out_of_range);
        expect_failure(database,"INSERT INTO emp VALUES (14,1,NULL,'c@x','2100-02-29');",error_code::value_out_of_range);
        expect_failure(database,"INSERT INTO emp VALUES (10,1,NULL,'c@x','2020-01-01');",error_code::duplicate_key);
        expect_failure(database,"INSERT INTO emp VALUES (14,1,NULL,'a@x','2020-01-01');",error_code::duplicate_key);
        expect_failure(database,"INSERT INTO emp VALUES (14,99,NULL,'c@x','2020-01-01');",error_code::foreign_key_violation);
        expect_failure(database,"DELETE FROM emp WHERE id = 10;",error_code::foreign_key_violation);
        expect_failure(database,"DELETE FROM dept WHERE id = 1;",error_code::foreign_key_violation);

        // Date range queries.
        CHECK((query(database,"SELECT id FROM emp WHERE hired > '2020-02-29' ORDER BY id;") ==
            std::vector<row>{{std::int32_t{11}},{std::int32_t{13}}}));

        // DROP PRIMARY KEY restores declared nullable=true on a table without FKs.
        (void)execute(database,"CREATE TABLE flex (id INT, v INT);");
        (void)execute(database,"ALTER TABLE flex ADD PRIMARY KEY (id);");
        expect_failure(database,"INSERT INTO flex VALUES (NULL,1);",error_code::not_null_violation);
        (void)execute(database,"ALTER TABLE flex DROP PRIMARY KEY;");
        CHECK(mutate(database,"INSERT INTO flex VALUES (NULL,1);") == 1);

        // Import service: \N, empty string, partial failure on line 3 preserves completed_rows=2.
        std::filesystem::path csv_path = fixture.path / "load.csv";
        {
            std::ofstream out(csv_path,std::ios::binary);
            out << "100,ok\n101,\n100,dup\n";
        }
        (void)execute(database,"CREATE TABLE imp (id INT, note VARCHAR(16), PRIMARY KEY (id));");
        failure_info partial = expect_failure(
            database,
            "LOAD DATA INFILE '" + csv_path.string() + "' INTO TABLE imp FIELDS TERMINATED BY ',';",
            error_code::duplicate_key);
        CHECK(partial.effect == failure_effect::completed_prefix);
        CHECK(partial.completed_rows == 2);
        CHECK(partial.input_line == 3);
        CHECK((query(database,"SELECT id, note FROM imp ORDER BY id;") ==
            std::vector<row>{{std::int32_t{100},std::string("ok")},{std::int32_t{101},std::string("")}}));
        database.shutdown();
    }

    // 2. Differential testing: unoptimized baseline vs full optimizer on joins, aggregates, sort, subqueries.
    auto run_suite = [&](bool optimized) -> std::vector<std::vector<row>>
    {
        engine_fixture local;
        local.options.optimization.enable_predicate_pushdown = optimized;
        local.options.optimization.enable_column_pruning = optimized;
        local.options.optimization.enable_index_scan = optimized;
        local.options.optimization.enable_index_join = optimized;
        local.options.optimization.enable_join_reordering = optimized;
        engine db(local.options);
        (void)execute(db,"CREATE DATABASE diffdb;");
        (void)execute(db,"USE diffdb;");
        (void)execute(db,"CREATE TABLE r (id INT, name VARCHAR(16), PRIMARY KEY (id));");
        (void)execute(db,"CREATE TABLE n (id INT, rid INT, val INT, PRIMARY KEY (id), FOREIGN KEY (rid) REFERENCES r(id));");
        (void)execute(db,"CREATE TABLE s (id INT, nid INT, bal FLOAT, PRIMARY KEY (id), FOREIGN KEY (nid) REFERENCES n(id));");
        CHECK(mutate(db,"INSERT INTO r VALUES (1,'ASIA'),(2,'EUROPE'),(3,'AFRICA');") == 3);
        CHECK(mutate(db,"INSERT INTO n VALUES (10,1,5),(11,1,15),(12,2,25),(13,3,NULL);") == 4);
        CHECK(mutate(db,"INSERT INTO s VALUES (100,10,10.5),(101,10,20.5),(102,11,5.0),(103,12,100.0);") == 4);

        std::vector<std::vector<row>> out;
        out.push_back(query(db,
            "SELECT s.id, r.name FROM s, n, r "
            "WHERE s.nid = n.id AND n.rid = r.id AND r.name = 'ASIA' AND s.bal > 6.0 ORDER BY s.id;"));
        out.push_back(query(db,
            "SELECT r.name, COUNT(*) FROM n, r WHERE r.id = n.rid GROUP BY n.rid ORDER BY r.name;"));
        out.push_back(query(db,
            "SELECT COUNT(*), SUM(val), AVG(val), MIN(val), MAX(val) FROM n;"));
        out.push_back(query(db,
            "SELECT id, val FROM n ORDER BY val ASC;"));
        out.push_back(query(db,
            "SELECT id, val FROM n ORDER BY val DESC;"));
        out.push_back(query(db,
            "SELECT id FROM s WHERE nid IN (SELECT id FROM n WHERE rid = (SELECT id FROM r WHERE name = 'ASIA')) ORDER BY id;"));
        db.shutdown();
        return out;
    };
    const auto baseline_out = run_suite(false);
    const auto optimized_out = run_suite(true);
    CHECK(baseline_out == optimized_out);
    CHECK(baseline_out[0].size() == 2);
    CHECK(baseline_out[1].size() == 3);

    // 3. Disk-spilling result_spool, rid_spool (cross-run dedup & merge), and external sort.
    {
        std::filesystem::path tmp = fixture.path / "spool_tmp";
        spool_options r_opts(256, 64 * 1024, tmp);
        result_schema schema{{"id",data_type::INT,false},{"txt",data_type::VARCHAR,true}};
        result_spool rsp(schema,r_opts);
        for(std::int32_t i = 0;i < 50;++i)
            rsp.append({i,std::string(20,'a')});
        rsp.seal();
        std::int32_t seen = 0;
        while(std::optional<row> item = rsp.next())
        {
            CHECK(std::get<std::int32_t>((*item)[0]) == seen);
            ++seen;
        }
        CHECK(seen == 50);
        rsp.finalize();

        spool_options id_opts(3 * sizeof(rid), 64 * 1024, tmp);
        rid_spool idsp(id_opts);
        for(std::uint32_t pass = 0;pass < 2;++pass)
            for(std::uint32_t s = 20;s-- > 0;)
            {
                rid r;
                r.pid = first_record_data_page + (s % 4);
                r.sid = s;
                idsp.append(r);
            }
        idsp.seal_sorted_unique();
        std::vector<rid> drained;
        while(std::optional<rid> r = idsp.next())
            drained.push_back(*r);
        idsp.finalize();
        CHECK(drained.size() == 20);
        for(std::size_t i = 1;i < drained.size();++i)
            CHECK(drained[i - 1].pid < drained[i].pid ||
                  (drained[i - 1].pid == drained[i].pid && drained[i - 1].sid < drained[i].sid));
    }
}

void engine_bloom_hash_join_and_bulk_import()
{
    // 1. Standalone Blocked Bloom Filter: zero false negatives & low false positive rate.
    {
        blocked_bloom_filter bf(20000, 256 * 1024, 12);
        for(std::int32_t i = 0; i < 20000; ++i)
            bf.insert_value(value{i});
        for(std::int32_t i = 0; i < 20000; ++i)
            CHECK(bf.might_contain_value(value{i}));
        std::size_t fp = 0;
        for(std::int32_t i = 20000; i < 40000; ++i)
            if(bf.might_contain_value(value{i}))
                ++fp;
        CHECK(fp < 400); // < 2% FPR at 12 bits/key
    }

    // 2. Differential tests: Baseline NLJ vs Hash Join vs Hash Join + Runtime Blocked Bloom Filter
    //    (including unindexed VARCHAR/INT/composite equi-joins, NULLs, duplicate multiplicity, and chunking).
    auto run_join_suite = [&](bool enable_hash, bool enable_bloom, std::size_t mem_budget)
    {
        engine_fixture local;
        local.options.result_buffer.memory_limit_bytes = mem_budget;
        local.options.optimization.enable_predicate_pushdown = enable_hash;
        local.options.optimization.enable_column_pruning = enable_hash;
        local.options.optimization.enable_index_scan = false;
        local.options.optimization.enable_index_join = false;
        local.options.optimization.enable_join_reordering = enable_hash;
        local.options.optimization.enable_hash_join = enable_hash;
        local.options.optimization.enable_runtime_bloom_filter = enable_bloom;

        engine db(local.options);
        (void)execute(db, "CREATE DATABASE hjdb;");
        (void)execute(db, "USE hjdb;");
        (void)execute(db, "CREATE TABLE a (k INT, tag VARCHAR(64), v INT);");
        (void)execute(db, "CREATE TABLE b (k INT, tag VARCHAR(64), w INT);");
        CHECK(mutate(db,
            "INSERT INTO a VALUES "
            "(1,'alpha',10),(1,'alpha',11),(2,'beta',20),(NULL,'gamma',30),(3,'delta',40),(5,NULL,50);") == 6);
        // Add extra wide rows so small mem_budget forces multi-chunk hash join + multiple bloom passes.
        std::string extra_a = "INSERT INTO a VALUES ";
        for(int i = 100; i < 220; ++i)
        {
            if(i > 100) extra_a += ",";
            extra_a += "(" + std::to_string(i) + ",'pad_" + std::string(40, 'x') + "'," + std::to_string(i) + ")";
        }
        extra_a += ";";
        CHECK(mutate(db, extra_a) == 120);
        CHECK(mutate(db,
            "INSERT INTO b VALUES "
            "(1,'alpha',100),(1,'other',101),(2,'beta',200),(2,'beta',201),(NULL,'gamma',300),(4,'delta',400),(5,NULL,500),(150,'match',600);") == 8);

        std::vector<std::vector<row>> out;
        // Single INT key with duplicates & NULLs (plus match in second build chunk!).
        out.push_back(query(db, "SELECT a.k, a.v, b.w FROM a, b WHERE a.k = b.k ORDER BY b.w;"));
        // Unindexed VARCHAR equi-join.
        out.push_back(query(db, "SELECT a.v, b.w FROM a, b WHERE a.tag = b.tag ORDER BY b.w;"));
        // Composite 2-column (INT + VARCHAR) equi-join with extra filter.
        out.push_back(query(db, "SELECT a.k, a.v, b.w FROM a, b WHERE a.k = b.k AND a.tag = b.tag AND b.w >= 100 ORDER BY b.w;"));
        // Empty build side.
        out.push_back(query(db, "SELECT a.k, b.w FROM a, b WHERE a.k = b.k AND a.v > 9999;"));
        db.shutdown();
        return out;
    };

    const auto nlj_res = run_join_suite(false, false, 8 * 1024 * 1024);
    const auto hj_res = run_join_suite(true, false, 8 * 1024 * 1024);
    const auto hj_bloom_res = run_join_suite(true, true, 8 * 1024 * 1024);
    // 16KB memory budget -> 8KB build chunk (< 126 wide rows), forcing multi-chunk hash join + bloom pushdown.
    const auto hj_chunked_res = run_join_suite(true, true, 16 * 1024);
    CHECK(nlj_res == hj_res);
    CHECK(nlj_res == hj_bloom_res);
    CHECK(nlj_res == hj_chunked_res);
    CHECK(nlj_res[0].size() == 8); // 2x2 for k=1 + 1x2 for k=2 + 1 for k=5 + 1 for k=150, NULLs excluded
    CHECK(nlj_res[3].empty());

    // 3. IN (subquery) overflow Blocked Bloom Filter (force tiny budget -> bloom fallback).
    {
        auto run_in_test = [&](std::size_t mem_budget)
        {
            engine_fixture local;
            local.options.result_buffer.memory_limit_bytes = mem_budget;
            engine db(local.options);
            (void)execute(db, "CREATE DATABASE indb;");
            (void)execute(db, "USE indb;");
            (void)execute(db, "CREATE TABLE src (x INT);");
            (void)execute(db, "CREATE TABLE sub_no_null (y INT);");
            (void)execute(db, "CREATE TABLE sub_with_null (y INT);");
            std::string ins_sub = "INSERT INTO sub_no_null VALUES ";
            std::string ins_sub_n = "INSERT INTO sub_with_null VALUES (NULL)";
            for(int i = 0; i < 3000; ++i)
            {
                if(i > 0) ins_sub += ",";
                ins_sub += "(" + std::to_string(i * 2) + ")";
                ins_sub_n += ",(" + std::to_string(i * 2) + ")";
            }
            ins_sub += ";";
            ins_sub_n += ";";
            CHECK(mutate(db, ins_sub) == 3000);
            CHECK(mutate(db, ins_sub_n) == 3001);
            CHECK(mutate(db, "INSERT INTO src VALUES (0),(1),(2),(3),(1000),(1001),(5998),(5999),(NULL);") == 9);

            std::vector<std::vector<row>> out;
            out.push_back(query(db, "SELECT x FROM src WHERE x IN (SELECT y FROM sub_no_null) ORDER BY x;"));
            out.push_back(query(db, "SELECT x FROM src WHERE x IN (SELECT y FROM sub_with_null) ORDER BY x;"));
            db.shutdown();
            return out;
        };

        const auto full_res = run_in_test(8 * 1024 * 1024);
        const auto bloom_res = run_in_test(64 * 1024); // budget/2 = 32KB < 3000 * 56B -> triggers Bloom overflow!
        CHECK(bloom_res == full_res);
        CHECK(bloom_res[0].size() == 4);
        CHECK(bloom_res[1].size() == 4);
    }

    // 4. Bulk import edge cases: composite leading-monotonic PK, out-of-order fallback,
    //    and incremental LOAD (>128 rows activating mutation_service Blocked Bloom Filter).
    {
        engine_fixture fixture;
        engine db(fixture.options);
        (void)execute(db, "CREATE DATABASE bulkdb;");
        (void)execute(db, "USE bulkdb;");
        (void)execute(db, "CREATE TABLE comp (a INT NOT NULL, b INT NOT NULL, v VARCHAR(16), PRIMARY KEY (a, b));");

        std::filesystem::path csv1 = fixture.path / "comp1.csv";
        {
            std::ofstream out(csv1, std::ios::binary);
            // Leading-monotonic composite PK (b wraps within same a, like TPC-H PARTSUPP).
            out << "1,10,x\n1,2,y\n1,5,z\n2,9,p\n2,1,q\n";
        }
        CHECK(mutate(db, "LOAD DATA INFILE '" + csv1.string() + "' INTO TABLE comp FIELDS TERMINATED BY ',';") == 5);
        CHECK(query(db, "SELECT COUNT(*) FROM comp;")[0][0] == value{std::int32_t{5}});

        // Incremental load into non-empty table (>150 rows -> activates lazy Bloom Filter in mutation_service).
        std::filesystem::path csv2 = fixture.path / "comp2.csv";
        {
            std::ofstream out(csv2, std::ios::binary);
            for(int i = 10; i < 210; ++i)
                out << i << ",1,row" << i << "\n";
        }
        CHECK(mutate(db, "LOAD DATA INFILE '" + csv2.string() + "' INTO TABLE comp FIELDS TERMINATED BY ',';") == 200);
        CHECK(query(db, "SELECT COUNT(*) FROM comp;")[0][0] == value{std::int32_t{205}});

        // Duplicate key during incremental bloom-enabled load must still fail accurately.
        std::filesystem::path csv3 = fixture.path / "comp3.csv";
        {
            std::ofstream out(csv3, std::ios::binary);
            out << "500,1,ok\n10,1,dup\n";
        }
        failure_info dup = expect_failure(
            db, "LOAD DATA INFILE '" + csv3.string() + "' INTO TABLE comp FIELDS TERMINATED BY ',';",
            error_code::duplicate_key);
        CHECK(dup.effect == failure_effect::completed_prefix);
        CHECK(dup.completed_rows == 1);
        CHECK(dup.input_line == 2);

        // Unsorted PK into empty table triggers bulk flush + incremental fallback cleanly.
        (void)execute(db, "CREATE TABLE uns (id INT, PRIMARY KEY (id));");
        std::filesystem::path csv4 = fixture.path / "uns.csv";
        {
            std::ofstream out(csv4, std::ios::binary);
            out << "10\n20\n5\n15\n";
        }
        CHECK(mutate(db, "LOAD DATA INFILE '" + csv4.string() + "' INTO TABLE uns FIELDS TERMINATED BY ',';") == 4);
        CHECK((query(db, "SELECT id FROM uns ORDER BY id;") ==
            std::vector<row>{{std::int32_t{5}},{std::int32_t{10}},{std::int32_t{15}},{std::int32_t{20}}}));
        db.shutdown();
    }
}

int main()
{
    try
    {
        engine_statements_and_restart();
        engine_subqueries_and_capabilities();
        engine_budget_failures();
        engine_lock_and_initialization();
        engine_invalid_catalog_and_lock();
        engine_constraints_date_import_and_spill();
        engine_bloom_hash_join_and_bulk_import();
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
