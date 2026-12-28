#include <db/execution/execution.h>
#include <db/parser/parser.h>
#include <db/storage/buffer_pool.h>
#include <fstream>
#include <cstdlib>

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace
{
using namespace db;

#define CHECK(condition) \
    do { \
        if(!(condition)) \
            throw std::runtime_error(std::string("line ") + std::to_string(__LINE__) + ": " #condition); \
    } while(false)

template<class Literal>
value bind_text(const std::string& text)
{
    Literal input;
    input.text = text;
    return binder{}.bind_literal(input);
}

template<class Literal>
void expect_bad_number(const std::string& text)
{
    Literal input;
    input.text = text;
    input.position.line = 3;
    input.position.column = 7;
    try
    {
        (void)binder{}.bind_literal(input);
        throw std::runtime_error("expected numeric error for: " + text);
    }
    catch(const db_error& error)
    {
        CHECK(error.code() == error_code::value_out_of_range);
        CHECK(error.context().operation == "bind_literal");
        CHECK(error.context().line == 3);
        CHECK(error.context().column == 7);
    }
}

void literal_boundaries()
{
    CHECK(std::get<std::int32_t>(bind_text<integer_literal>("0001")) == 1);
    CHECK(std::get<std::int32_t>(bind_text<integer_literal>("2147483647")) ==
          std::numeric_limits<std::int32_t>::max());
    CHECK(std::get<std::int32_t>(bind_text<integer_literal>("-2147483648")) ==
          std::numeric_limits<std::int32_t>::min());
    for(const char* text : {"2147483648", "-2147483649", "999999999999999999999999",
                            "", "abc", "123abc", "1.5"})
        expect_bad_number<integer_literal>(text);

    CHECK(std::get<double>(bind_text<floating_literal>("-2.5")) == -2.5);
    CHECK(std::get<double>(bind_text<floating_literal>("4.")) == 4.0);
    for(const char* text : {"", "abc", "1.5abc", "nan", "inf", "-inf"})
        expect_bad_number<floating_literal>(text);
    expect_bad_number<floating_literal>(std::string(400, '9') + ".0");

    CHECK(std::get<std::string>(bind_text<string_literal>("''")).empty());
    CHECK(std::get<std::string>(bind_text<string_literal>("'a;汉\\b'")) == "a;汉\\b");
    CHECK(std::get<std::string>(bind_text<string_literal>("'NULL'")) == "NULL");
    CHECK(std::holds_alternative<std::monostate>(bind_text<null_literal>("NULL")));
}

void parsed_literals_own_values()
{
    row values;
    {
        auto ast = parser{}.parse_one("INSERT INTO t VALUES (42, -2.5, 'hello', NULL);");
        const auto* insert = dynamic_cast<const insert_statement*>(ast.get());
        CHECK(insert != nullptr);
        for(const auto& input : insert->rows.at(0))
            values.push_back(binder{}.bind_literal(*input));
    }
    CHECK(values.size() == 4);
    CHECK(std::get<std::int32_t>(values[0]) == 42);
    CHECK(std::get<double>(values[1]) == -2.5);
    CHECK(std::get<std::string>(values[2]) == "hello");
    CHECK(std::holds_alternative<std::monostate>(values[3]));
}
struct binding_fixture
{
    std::filesystem::path path;
    catalog_store store;
    file_manager files;
    buffer_pool_manager buffers;
    std::unique_ptr<database_manager> catalog;

    static std::filesystem::path make_temp()
    {
        std::string pattern = (std::filesystem::temp_directory_path() / "idbs_binding_XXXXXX").string();
        char * directory = ::mkdtemp(pattern.data());
        if(directory == nullptr)
            throw std::runtime_error("mkdtemp failed");
        return directory;
    }

    binding_fixture():path(make_temp()),store(path),buffers(files,4)
    {
        store.init_meta();
        database_catalog database;
        database.id = 1;
        create_table_request request;
        request.name = "t";
        request.columns = {{"id",data_type::INT},{"v",data_type::INT},
                           {"name",data_type::VARCHAR,16},{"score",data_type::FLOAT}};
        request.primary_key = primary_key_definition{{"id"},"pk_t"};
        database.tables.push_back(from_definition(request,database));
        request.name = "u";
        request.columns = {{"id",data_type::INT},{"tid",data_type::INT}};
        request.primary_key = primary_key_definition{{"id"},"pk_u"};
        request.foreign_keys = {foreign_key_definition{{"tid"},"t",{"id"},"fk_t"}};
        database.tables.push_back(from_definition(request,database));
        request.name = "q";
        request.columns = {{"id",data_type::INT},{"name",data_type::VARCHAR,16},{"score",data_type::FLOAT}};
        request.primary_key.reset();
        request.foreign_keys.clear();
        database.tables.push_back(from_definition(request,database));
        index_schema index;
        index.id = database.next_object_id++;
        index.name = "idx_name";
        index.columns = {database.tables[0].columns[2].id};
        index.file_path = "indexes/" + std::to_string(index.id) + ".bpt";
        database.tables[0].indexes.push_back(index);
        std::filesystem::path directory = path / "databases/1";
        std::filesystem::create_directories(directory / "tables");
        std::filesystem::create_directories(directory / "indexes");
        for(const table_schema& table : database.tables)
        {
            // Deliberately invalid record files: successful binding proves it
            // never opens/decodes heap data, even for INSERT and ALTER.
            std::ofstream(directory / table.heap_path).close();
            for(const index_schema& item : table.indexes)
                std::ofstream(directory / item.file_path).close();
        }
        for(table_schema& table : database.tables)
            for(index_schema& item : table.indexes)
                item.state = index_state::ready;
        store.save_database(database);
        root_catalog root = store.load_root();
        root.databases.push_back({1,"school"});
        root.next_database_id = 2;
        store.save_root(root);
        catalog = std::make_unique<database_manager>(store,files,buffers);
    }

    ~binding_fixture()
    {
        catalog.reset();
        std::error_code ignored;
        std::filesystem::remove_all(path,ignored);
    }

    bound_statement bind(const std::string& sql)
    {
        node_ptr<statement> ast = parser{}.parse_one(sql);
        return binder{}.bind(*ast,*catalog);
    }

    void bad(const std::string& sql,error_code code)
    {
        try
        {
            (void)bind(sql);
            throw std::runtime_error("expected binding error: " + sql);
        }
        catch(const db_error& error)
        {
            if(error.code() != code)
                throw std::runtime_error(sql + ": " + error.what() + " (wrong error code)");
            CHECK(error.context().line.has_value());
            CHECK(error.context().column.has_value());
        }
    }
};

void statement_binding()
{
    binding_fixture fixture;
    CHECK(std::holds_alternative<bound_create_database>(fixture.bind("CREATE DATABASE newdb;")));
    CHECK(std::get<bound_drop_database>(fixture.bind("DROP DATABASE school;")).id == 1);
    CHECK(std::get<bound_use_database>(fixture.bind("USE school;")).id == 1);
    CHECK(!fixture.catalog->current_database()); // Binding USE does not execute it.
    CHECK(std::holds_alternative<bound_show_databases>(fixture.bind("SHOW DATABASES;")));
    CHECK(std::holds_alternative<bound_noop>(fixture.bind("NULL;")));
    CHECK(std::holds_alternative<bound_noop>(fixture.bind("-- comment;")));
    fixture.bad("SHOW TABLES;",error_code::no_database);
    fixture.bad("SELECT * FROM t;",error_code::no_database);
    fixture.bad("USE missing;",error_code::object_not_found);
    fixture.bad("CREATE DATABASE school;",error_code::object_exists);
    fixture.catalog->use_database(1);
    database_catalog before = fixture.store.load_database(1);

    CHECK(std::holds_alternative<bound_show_tables>(fixture.bind("SHOW TABLES;")));
    CHECK(std::get<bound_show_indexes>(fixture.bind("SHOW INDEXES;")).tables.size() == 3);
    CHECK(std::get<bound_describe_table>(fixture.bind("DESC t;")).table.schema.name == "t");
    CHECK(std::holds_alternative<bound_drop_table>(fixture.bind("DROP TABLE q;")));
    fixture.bad("DROP TABLE t;",error_code::dependency_exists);
    fixture.bad("DESC missing;",error_code::object_not_found);

    bound_select query = std::get<bound_select>(fixture.bind(
        "SELECT t.name,u.id FROM t,u WHERE t.id = u.tid AND t.v <> 0 AND t.id < 10 "
        "AND t.id <= 9 AND t.id > 0 AND t.id >= 1 AND t.v IS NULL AND t.score IS NOT NULL "
        "AND t.name LIKE 'a%' AND t.id IN (1,2,NULL) ORDER BY t.name DESC LIMIT 10 OFFSET 2;"));
    CHECK(query.tables.size() == 2 && query.where.size() == 10);
    CHECK(query.columns[0].label == "name" && query.columns[1].label == "id");
    CHECK(std::get<bound_column>(query.projection[1]).source_index == 1);
    CHECK(query.order_by->direction == sort_direction::descending);
    CHECK(query.limit->count == 10 && query.limit->offset == 2);
    CHECK(std::get<bound_select>(fixture.bind("SELECT * FROM t,u;")).columns.size() == 6);
    CHECK(std::get<bound_select>(fixture.bind("SELECT id,id FROM t ORDER BY id ASC;")).columns.size() == 2);
    query = std::get<bound_select>(fixture.bind("SELECT COUNT(*),COUNT(v),AVG(v),SUM(v),MIN(name),MAX(score) FROM t;"));
    CHECK(query.columns[0].type == data_type::INT && !query.columns[0].nullable);
    CHECK(query.columns[2].type == data_type::FLOAT && query.columns[2].nullable);
    CHECK(query.columns[4].type == data_type::VARCHAR);
    CHECK(std::get<bound_select>(fixture.bind("SELECT v,COUNT(*) FROM t GROUP BY v ORDER BY v;")).group_by->ordinal == 1);
    CHECK(std::get<bound_select>(fixture.bind("SELECT id FROM t LIMIT 18446744073709551615;")).limit->count == UINT64_MAX);

    query = std::get<bound_select>(fixture.bind("SELECT id FROM t WHERE id IN (SELECT tid FROM u WHERE u.tid = t.id);"));
    const bound_select& inner = *std::get<bound_subquery>(std::get<bound_in>(query.where[0]).right).query;
    const bound_column& outer_column = std::get<bound_column>(std::get<bound_comparison>(inner.where[0]).right);
    CHECK(outer_column.scope_depth == 1 && outer_column.ordinal == 0);
    CHECK(std::get<bound_select>(fixture.bind("SELECT id FROM t WHERE id = (SELECT MAX(tid) FROM u);")).where.size() == 1);
    fixture.bad("SELECT id FROM t,u;",error_code::ambiguous_column);
    fixture.bad("SELECT missing FROM t;",error_code::object_not_found);
    fixture.bad("SELECT q.id FROM t;",error_code::object_not_found);
    fixture.bad("SELECT id FROM t WHERE id = NULL AND missing = 1;",error_code::object_not_found);
    fixture.bad("SELECT id FROM t WHERE id = score;",error_code::type_mismatch);
    fixture.bad("SELECT id FROM t WHERE id IN (1,'x');",error_code::type_mismatch);
    fixture.bad("SELECT id FROM t WHERE id LIKE 'x';",error_code::type_mismatch);
    fixture.bad("SELECT id FROM t WHERE id IN (SELECT id,tid FROM u);",error_code::invalid_argument);
    fixture.bad("SELECT id FROM t WHERE id = (SELECT name FROM q);",error_code::type_mismatch);
    fixture.bad("SELECT name,COUNT(*) FROM t;",error_code::invalid_argument);
    fixture.bad("SELECT name,COUNT(*) FROM t GROUP BY v;",error_code::invalid_argument);
    CHECK(std::holds_alternative<bound_select>(fixture.bind("SELECT name,COUNT(*) FROM t GROUP BY id;")));
    fixture.bad("SELECT COUNT(*) FROM t ORDER BY id;",error_code::invalid_argument);
    fixture.bad("SELECT SUM(name) FROM t;",error_code::type_mismatch);
    fixture.bad("SELECT id FROM t LIMIT 18446744073709551616;",error_code::value_out_of_range);
    fixture.bad("SELECT id FROM t WHERE id IN (SELECT id FROM q,t WHERE t.missing = 1);",error_code::object_not_found);

    bound_insert insert = std::get<bound_insert>(fixture.bind("INSERT INTO t VALUES (1,2,'a',3.0),(2,NULL,NULL,NULL);"));
    CHECK(insert.rows.size() == 2 && std::get<std::string>(insert.rows[0][2]) == "a");
    fixture.bad("INSERT INTO t VALUES (1,2,'a',3.0),(2,3,'b',4);",error_code::type_mismatch);
    fixture.bad("INSERT INTO t VALUES (NULL,2,'a',3.0);",error_code::not_null_violation);
    fixture.bad("INSERT INTO t VALUES (1);",error_code::invalid_argument);
    fixture.bad("INSERT INTO t VALUES (1,2,'12345678901234567',3.0);",error_code::value_out_of_range);
    CHECK(std::get<bound_update>(fixture.bind("UPDATE t SET name = 'b',v = NULL WHERE id = 1;")).assignments.size() == 2);
    fixture.bad("UPDATE t SET id = 1,id = 2 WHERE id = 1;",error_code::invalid_argument);
    fixture.bad("UPDATE t SET id = NULL WHERE id = 1;",error_code::not_null_violation);
    CHECK(std::get<bound_delete>(fixture.bind("DELETE FROM t;")).where.empty());
    CHECK(std::get<bound_delete>(fixture.bind("DELETE FROM t WHERE v IS NOT NULL;")).where.size() == 1);
    bound_load load = std::get<bound_load>(fixture.bind("LOAD DATA INFILE '/no/such/file' INTO TABLE t FIELDS TERMINATED BY ',';"));
    CHECK(load.input_path == "/no/such/file" && load.delimiter == ",");
    fixture.bad("LOAD DATA INFILE 'x' INTO TABLE t FIELDS TERMINATED BY '';",error_code::invalid_argument);

    bound_create_table table = std::get<bound_create_table>(fixture.bind(
        "CREATE TABLE child (id INT NOT NULL DEFAULT 1, parent INT, name VARCHAR(8) DEFAULT '', "
        "score FLOAT DEFAULT 2.5, PRIMARY KEY pk_child(id), FOREIGN KEY fk_parent(parent) REFERENCES t(id));"));
    CHECK(table.primary_key->columns[0] == 0);
    CHECK(table.foreign_keys[0].parent_table->schema.name == "t");
    table = std::get<bound_create_table>(fixture.bind(
        "CREATE TABLE tree (FOREIGN KEY(parent) REFERENCES tree(id), parent INT, PRIMARY KEY(id), id INT);"));
    CHECK(table.foreign_keys[0].references_self && !table.foreign_keys[0].parent_table);
    CHECK(std::holds_alternative<bound_create_table>(fixture.bind(
        "CREATE TABLE anonymous_key (id INT, PRIMARY KEY(id), FOREIGN KEY pk_2(id) REFERENCES t(id));")));
    fixture.bad("CREATE TABLE bad (id INT, PRIMARY KEY same(id), FOREIGN KEY same(id) REFERENCES t(id));",error_code::object_exists);
    fixture.bad("CREATE TABLE bad (id INT, FOREIGN KEY same(id) REFERENCES t(id), FOREIGN KEY same(id) REFERENCES t(id));",error_code::object_exists);
    fixture.bad("CREATE TABLE t (id INT);",error_code::object_exists);
    fixture.bad("CREATE TABLE bad (id INT,id FLOAT);",error_code::invalid_argument);
    fixture.bad("CREATE TABLE bad (name VARCHAR(4294967297));",error_code::value_out_of_range);
    fixture.bad("CREATE TABLE bad (id INT NOT NULL DEFAULT NULL);",error_code::not_null_violation);
    fixture.bad("CREATE TABLE bad (id INT DEFAULT NULL, PRIMARY KEY(id));",error_code::not_null_violation);
    fixture.bad("CREATE TABLE bad (id INT, PRIMARY KEY(id), PRIMARY KEY(id));",error_code::primary_key_definition);
    fixture.bad("CREATE TABLE bad (id INT, FOREIGN KEY(id) REFERENCES t(v));",error_code::foreign_key_violation);
    fixture.bad("CREATE TABLE bad (id FLOAT, FOREIGN KEY(id) REFERENCES t(id));",error_code::foreign_key_violation);

    CHECK(std::holds_alternative<bound_add_index>(fixture.bind("ALTER TABLE q ADD INDEX idx_q(id);")));
    CHECK(std::holds_alternative<bound_add_index>(fixture.bind("ALTER TABLE q ADD INDEX(id);")));
    CHECK(std::holds_alternative<bound_add_unique>(fixture.bind("ALTER TABLE q ADD UNIQUE uq_name(name);")));
    CHECK(std::holds_alternative<bound_add_primary_key>(fixture.bind("ALTER TABLE q ADD CONSTRAINT pk_q PRIMARY KEY(id);")));
    CHECK(std::holds_alternative<bound_add_foreign_key>(fixture.bind("ALTER TABLE q ADD CONSTRAINT fk_q FOREIGN KEY(id) REFERENCES t(id);")));
    CHECK(std::holds_alternative<bound_drop_index>(fixture.bind("ALTER TABLE t DROP INDEX idx_name;")));
    CHECK(std::holds_alternative<bound_drop_primary_key>(fixture.bind("ALTER TABLE u DROP PRIMARY KEY;")));
    CHECK(std::holds_alternative<bound_drop_primary_key>(fixture.bind("ALTER TABLE u DROP PRIMARY KEY pk_u;")));
    CHECK(std::holds_alternative<bound_drop_foreign_key>(fixture.bind("ALTER TABLE u DROP FOREIGN KEY fk_t;")));
    fixture.bad("ALTER TABLE t ADD PRIMARY KEY(v);",error_code::primary_key_definition);
    fixture.bad("ALTER TABLE q ADD INDEX(id,id);",error_code::invalid_argument);
    fixture.bad("ALTER TABLE t ADD INDEX idx_name(id);",error_code::object_exists);
    fixture.bad("ALTER TABLE t DROP PRIMARY KEY;",error_code::dependency_exists);
    fixture.bad("ALTER TABLE t DROP INDEX missing;",error_code::object_not_found);
    fixture.bad("ALTER TABLE u DROP FOREIGN KEY missing;",error_code::object_not_found);
    try
    {
        (void)fixture.bind("SELECT id FROM t WHERE\n  missing = 1;");
        CHECK(false);
    }
    catch(const db_error& error)
    {
        CHECK(error.code() == error_code::object_not_found);
        CHECK(error.context().line == 2 && error.context().column == 3);
    }
    CHECK(fixture.catalog->current_database() == 1);
    database_catalog after = fixture.store.load_database(1);
    CHECK(after.next_object_id == before.next_object_id && after.tables.size() == before.tables.size());
    for(const table_schema& item : after.tables)
        CHECK(std::filesystem::file_size(fixture.path / "databases/1" / item.heap_path) == 0);
}

template<class F>
void expect_scan_error(error_code code,F&& operation)
{
    try
    {
        operation();
        throw std::runtime_error("expected scan error");
    }
    catch(const db_error& error)
    {
        CHECK(error.code() == code);
    }
}

struct scan_fixture
{
    std::filesystem::path path;
    catalog_store store;
    file_manager files;
    buffer_pool_manager buffers;
    std::unique_ptr<database_manager> catalog;
    database_id database;
    table_id table;

    scan_fixture():path(binding_fixture::make_temp()),store(path),buffers(files,3)
    {
        store.init_meta();
        catalog = std::make_unique<database_manager>(store,files,buffers);
        statement_context context;
        database = catalog->create_database("scan_db",context);
        catalog->use_database(database);
        create_table_request request;
        request.name = "items";
        request.columns = {{"id",data_type::INT,0,false},
                           {"name",data_type::VARCHAR,128},
                           {"score",data_type::FLOAT}};
        table = catalog->create_table(request,context);
    }

    ~scan_fixture()
    {
        catalog.reset();
        std::error_code ignored;
        std::filesystem::remove_all(path,ignored);
    }

    bound_table snapshot() const
    {
        return {database,catalog->describe_table(table)};
    }
};

void seq_scan_lifecycle()
{
    scan_fixture fixture;
    bound_table table = fixture.snapshot();
    seq_scan_executor scan(*fixture.catalog,table);
    const result_schema * schema = &scan.schema();
    CHECK(schema->size() == 3);
    CHECK((*schema)[0].label == "id" && !(*schema)[0].nullable);
    CHECK((*schema)[1].label == "name" && (*schema)[1].nullable);
    CHECK((*schema)[2].type == data_type::FLOAT);
    expect_scan_error(error_code::internal_error,[&]{(void)scan.next();});
    scan.open();
    expect_scan_error(error_code::internal_error,[&]{scan.open();});
    expect_scan_error(error_code::resource_busy,[&]{fixture.catalog->close();});
    CHECK(!scan.next());
    CHECK(!scan.next());
    expect_scan_error(error_code::internal_error,[&]{scan.open();});
    scan.close();
    scan.close();
    CHECK(&scan.schema() == schema && schema->size() == 3);
    expect_scan_error(error_code::internal_error,[&]{(void)scan.next();});
    expect_scan_error(error_code::internal_error,[&]{scan.open();});

    seq_scan_executor unopened(*fixture.catalog,table);
    unopened.close();
    unopened.close();
    expect_scan_error(error_code::internal_error,[&]{unopened.open();});
    fixture.catalog->close(); // No lease remains, even though scan objects survive.

    seq_scan_executor no_database(*fixture.catalog,table);
    expect_scan_error(error_code::no_database,[&]{no_database.open();});
    fixture.catalog->use_database(fixture.database);
    expect_scan_error(error_code::internal_error,[&]{no_database.open();});
    expect_scan_error(error_code::internal_error,[&]{(void)no_database.next();});

    table.schema.id = invalid_table_id;
    seq_scan_executor missing(*fixture.catalog,table);
    expect_scan_error(error_code::object_not_found,[&]{missing.open();});
    expect_scan_error(error_code::internal_error,[&]{(void)missing.next();});
    fixture.catalog->close();

    statement_context context;
    database_id other = fixture.catalog->create_database("other",context);
    fixture.catalog->use_database(other);
    table.schema.id = fixture.table;
    seq_scan_executor wrong_database(*fixture.catalog,table);
    expect_scan_error(error_code::no_database,[&]{wrong_database.open();});
    fixture.catalog->close();
}

void seq_scan_rows_and_cleanup()
{
    scan_fixture fixture;
    {
        table_lease lease = fixture.catalog->open_table(fixture.table);
        for(std::int32_t i = 0;i < 300;++i)
        {
            row values{value{i},value{std::string("row_") + std::to_string(i)},value{double(i) + 0.5}};
            if(i == 1)
                values[1] = std::monostate{};
            (void)lease.records().insert(lease.codec().encode(values));
        }
    }
    bound_table table = fixture.snapshot();
    {
        seq_scan_executor scan(*fixture.catalog,table);
        scan.open();
        std::optional<row> first = scan.next();
        CHECK(first && std::get<std::int32_t>((*first)[0]) == 0);
        expect_scan_error(error_code::internal_error,[&]{scan.open();});
        std::optional<row> second = scan.next();
        CHECK(second && std::get<std::int32_t>((*second)[0]) == 1);
        CHECK(std::holds_alternative<std::monostate>((*second)[1]));
        for(std::int32_t i = 2;i < 300;++i)
        {
            std::optional<row> current = scan.next();
            CHECK(current && std::get<std::int32_t>((*current)[0]) == i);
            CHECK(std::get<double>((*current)[2]) == double(i) + 0.5);
        }
        CHECK(!scan.next() && !scan.next());
        CHECK(std::get<std::string>((*first)[1]) == "row_0");
        CHECK(std::get<double>((*first)[2]) == 0.5);
        fixture.buffers.check_invariants();
        // Deliberately omit close(): destructor must release the lease.
    }
    fixture.catalog->close();
    fixture.catalog->use_database(fixture.database);
    {
        seq_scan_executor scan(*fixture.catalog,table);
        scan.open();
        CHECK(scan.next().has_value());
        scan.close(); // Early close releases resources as well.
    }
    fixture.catalog->close();
}

void seq_scan_decode_failure()
{
    scan_fixture fixture;
    {
        table_lease lease = fixture.catalog->open_table(fixture.table);
        record_bytes valid = lease.codec().encode({std::int32_t{1},std::string("ok"),2.5});
        (void)lease.records().insert(valid);
        record_bytes corrupt = valid;
        corrupt[0] |= std::byte{0x80}; // Unused null-bitmap bit: invalid encoded row.
        (void)lease.records().insert(corrupt);
        (void)lease.records().insert(valid);
    }
    seq_scan_executor scan(*fixture.catalog,fixture.snapshot());
    scan.open();
    CHECK(scan.next().has_value());
    expect_scan_error(error_code::invalid_format,[&]{(void)scan.next();});
    // Failure must not look like EOF, or allow resuming after the bad row.
    expect_scan_error(error_code::internal_error,[&]{(void)scan.next();});
    expect_scan_error(error_code::internal_error,[&]{scan.open();});
    fixture.catalog->close(); // Failure released its lease before destruction.
    scan.close();
}

void seq_scan_read_failure()
{
    scan_fixture fixture;
    {
        table_lease lease = fixture.catalog->open_table(fixture.table);
        (void)lease.records().insert(lease.codec().encode({std::int32_t{1},std::string("ok"),2.5}));
    }
    seq_scan_executor scan(*fixture.catalog,fixture.snapshot());
    scan.open();
    std::string path = (fixture.path / "pinned.db").string();
    fixture.files.create_file(path);
    file_id file = fixture.files.open_file(path);
    std::vector<page_guard> guards;
    for(std::size_t i = 0;i < fixture.buffers.frame_count();++i)
        guards.push_back(fixture.buffers.new_page(file));
    // All frames belong to another file and are pinned: record_scan::next fails.
    expect_scan_error(error_code::buffer_exhausted,[&]{(void)scan.next();});
    expect_scan_error(error_code::internal_error,[&]{(void)scan.next();});
    fixture.catalog->close();
    guards.clear();
    fixture.buffers.close_file(file);
    fixture.buffers.check_invariants();
}

void seq_scan_primary_key_schema()
{
    binding_fixture fixture;
    fixture.catalog->use_database(1);
    bound_select query = std::get<bound_select>(fixture.bind("SELECT * FROM t;"));
    CHECK(query.tables[0].schema.columns[0].declared_nullable);
    seq_scan_executor scan(*fixture.catalog,std::move(query.tables[0]));
    CHECK(!scan.schema()[0].nullable); // Effective NOT NULL from primary key.
    CHECK(scan.schema()[1].nullable);
    // The placeholder heap is intentionally invalid. Schema needs no heap I/O.
    expect_scan_error(error_code::invalid_format,[&]{scan.open();});
    expect_scan_error(error_code::internal_error,[&]{(void)scan.next();});
    fixture.catalog->close();
}

struct executor_log
{
    int opens = 0;
    int reads = 0;
    int closes = 0;
    bool active = false;
    bool fail_open = false;
    std::optional<std::size_t> fail_row;
};

class values_executor final : public executor
{
private:
    result_schema columns_;
    std::vector<row> rows_;
    std::shared_ptr<executor_log> log_;
    std::size_t position_ = 0;

    void do_open() override
    {
        ++log_->opens;
        log_->active = true;
        if(log_->fail_open)
            throw db_error(error_code::io_error,"injected open failure");
    }

    std::optional<row> do_next() override
    {
        ++log_->reads;
        if(log_->fail_row && position_ == *log_->fail_row)
            throw db_error(error_code::io_error,"injected read failure");
        if(position_ == rows_.size())
            return std::nullopt;
        return rows_[position_++];
    }

    void do_close() noexcept override
    {
        ++log_->closes;
        log_->active = false;
    }

public:
    values_executor(result_schema columns,std::vector<row> rows,
                    std::shared_ptr<executor_log> log)
        : columns_(std::move(columns)),rows_(std::move(rows)),log_(std::move(log)) {}

    ~values_executor() noexcept override { close(); }
    const result_schema& schema() const noexcept override { return columns_; }
};

result_schema integer_schema()
{
    return {{"id",data_type::INT,true}};
}

std::unique_ptr<executor> values_input(std::vector<row> rows,
    result_schema schema = integer_schema(),
    std::shared_ptr<executor_log> log = std::make_shared<executor_log>())
{
    return std::make_unique<values_executor>(std::move(schema),std::move(rows),std::move(log));
}

bound_column filter_column(std::size_t ordinal = 0,data_type type = data_type::INT)
{
    bound_column result;
    result.ordinal = ordinal;
    result.type = type;
    return result;
}

std::vector<row> collect_rows(executor& pipeline)
{
    pipeline.open();
    std::vector<row> result;
    while(std::optional<row> values = pipeline.next())
        result.push_back(std::move(*values));
    CHECK(!pipeline.next());
    pipeline.close();
    return result;
}

void filter_predicates()
{
    std::vector<row> inputs{{std::int32_t{-1}},{std::int32_t{0}},{std::int32_t{1}},{std::monostate{}}};
    std::vector<comparison_operator> operations{
        comparison_operator::equal,comparison_operator::not_equal,comparison_operator::less,
        comparison_operator::less_equal,comparison_operator::greater,comparison_operator::greater_equal};
    std::vector<std::vector<row>> expected{
        {{std::int32_t{0}}},{{std::int32_t{-1}},{std::int32_t{1}}},{{std::int32_t{-1}}},
        {{std::int32_t{-1}},{std::int32_t{0}}},{{std::int32_t{1}}},{{std::int32_t{0}},{std::int32_t{1}}}};
    for(std::size_t i = 0;i < operations.size();++i)
    {
        bound_filter predicates;
        predicates.emplace_back(bound_comparison{filter_column(),operations[i],value{std::int32_t{0}}});
        filter_executor filter(values_input(inputs),std::move(predicates));
        CHECK(collect_rows(filter) == expected[i]);
    }
    {
        bound_filter predicates;
        predicates.emplace_back(bound_comparison{filter_column(),comparison_operator::equal,value{std::monostate{}}});
        filter_executor filter(values_input(inputs),std::move(predicates));
        CHECK(collect_rows(filter).empty());
    }
    for(bool negated : {false,true})
    {
        bound_filter predicates;
        predicates.emplace_back(bound_null_check{filter_column(),negated});
        filter_executor filter(values_input(inputs),std::move(predicates));
        std::vector<row> result = collect_rows(filter);
        CHECK(result.size() == (negated ? 3 : 1));
        if(!negated)
            CHECK(std::holds_alternative<std::monostate>(result[0][0]));
    }
    {
        bound_filter predicates;
        predicates.emplace_back(bound_in{filter_column(),std::vector<value>{std::monostate{},std::int32_t{1},std::int32_t{1}}});
        predicates.emplace_back(bound_comparison{filter_column(),comparison_operator::greater,value{std::int32_t{0}}});
        filter_executor filter(values_input(inputs),std::move(predicates));
        CHECK((collect_rows(filter) == std::vector<row>{{std::int32_t{1}}}));
    }
    {
        result_schema schema{{"a",data_type::INT,true},{"b",data_type::INT,true}};
        bound_filter predicates;
        predicates.emplace_back(bound_comparison{filter_column(0),comparison_operator::less,filter_column(1)});
        filter_executor filter(values_input({{std::int32_t{1},std::int32_t{2}},
            {std::int32_t{2},std::int32_t{1}},{std::monostate{},std::int32_t{2}}},schema),std::move(predicates));
        CHECK((collect_rows(filter) == std::vector<row>{{std::int32_t{1},std::int32_t{2}}}));
    }
    {
        bound_filter predicates;
        predicates.emplace_back(bound_comparison{filter_column(0,data_type::FLOAT),comparison_operator::greater,value{1.0}});
        filter_executor filter(values_input({{1.01},{0.5},{std::monostate{}}},{{"d",data_type::FLOAT,true}}),std::move(predicates));
        CHECK((collect_rows(filter) == std::vector<row>{{1.01}}));
    }
    {
        filter_executor filter(values_input(inputs),{});
        CHECK(collect_rows(filter) == inputs);
    }
}

void filter_like()
{
    struct like_case { std::string input; std::string pattern; bool matches; };
    std::vector<like_case> cases{
        {"","",true},{"","%",true},{"","_",false},{"abc","a_c",true},
        {"abc","a_",false},{"abc","%b%",true},{"abcbc","%bc",true},
        {"abc","a%%c",true},{"abx","%bc",false},{"abc","abc%",true},
        {"汉字","__",true},{"汉字","_",false},{"汉字","%字",true},
        {"a\\b","a\\b",true},{std::string("a\0b",3),"a_b",true}};
    for(const like_case& item : cases)
    {
        bound_filter predicates;
        predicates.emplace_back(bound_like{filter_column(0,data_type::VARCHAR),item.pattern});
        filter_executor filter(values_input({{item.input},{std::monostate{}}},{{"s",data_type::VARCHAR,true}}),std::move(predicates));
        CHECK(collect_rows(filter).size() == (item.matches ? 1 : 0));
    }
}

void projection_rows()
{
    result_schema input{{"id",data_type::INT,true},{"name",data_type::VARCHAR,true}};
    result_schema output{input[1],input[0],input[1]};
    output[0].label = "renamed";
    projection_executor projection(values_input({{std::int32_t{1},std::string("a")},
        {std::int32_t{2},std::monostate{}}},input),{1,0,1},output);
    CHECK(projection.schema()[0].label == "renamed");
    projection.open();
    std::optional<row> first = projection.next();
    CHECK((first == row{std::string("a"),std::int32_t{1},std::string("a")}));
    (*first)[0] = std::string("changed");
    CHECK(std::get<std::string>((*first)[2]) == "a"); // Duplicated cells own their values.
    CHECK((projection.next() == row{std::monostate{},std::int32_t{2},std::monostate{}}));
    CHECK(std::get<std::string>((*first)[2]) == "a");
    CHECK(!projection.next() && !projection.next());
    projection.close();
    CHECK(projection.schema().size() == 3);
    projection_executor empty(values_input({},input),{1,0},result_schema{input[1],input[0]});
    CHECK(collect_rows(empty).empty() && empty.schema().size() == 2);
}

void wrapper_validation_and_lifecycle()
{
    expect_scan_error(error_code::invalid_argument,[]{filter_executor filter(nullptr,{});});
    expect_scan_error(error_code::invalid_argument,[]{projection_executor projection(nullptr,{},{});});
    expect_scan_error(error_code::invalid_argument,[]{projection_executor projection(values_input({}),{1},integer_schema());});
    expect_scan_error(error_code::invalid_argument,[]{projection_executor projection(values_input({}),{0},{});});
    expect_scan_error(error_code::invalid_argument,[]{projection_executor projection(values_input({}),{0},{{"s",data_type::VARCHAR,true}});});
    expect_scan_error(error_code::invalid_argument,[]{projection_executor projection(values_input({}),{0},{{"id",data_type::INT,false}});});
    expect_scan_error(error_code::invalid_argument,[]{
        bound_filter predicates;
        predicates.emplace_back(bound_comparison{filter_column(),comparison_operator::equal,value{std::monostate{}}});
        predicates.emplace_back(bound_null_check{filter_column(99),false});
        filter_executor filter(values_input({}),std::move(predicates));
    });
    expect_scan_error(error_code::type_mismatch,[]{
        bound_filter predicates;
        predicates.emplace_back(bound_in{filter_column(),std::vector<value>{std::string("wrong")}});
        filter_executor filter(values_input({}),std::move(predicates));
    });
    expect_scan_error(error_code::invalid_argument,[]{
        bound_column column = filter_column();
        column.source_index = 1;
        bound_filter predicates;
        predicates.emplace_back(bound_null_check{column,false});
        filter_executor filter(values_input({}),std::move(predicates));
    });

    for(int failure = 0;failure < 3;++failure)
    {
        std::shared_ptr<executor_log> log = std::make_shared<executor_log>();
        log->fail_open = failure == 1;
        if(failure == 2)
            log->fail_row = 0;
        {
            std::unique_ptr<executor> filter = std::make_unique<filter_executor>(values_input({{std::int32_t{1}}},integer_schema(),log),bound_filter{});
            projection_executor projection(std::move(filter),{0},integer_schema());
            expect_scan_error(error_code::internal_error,[&]{(void)projection.next();});
            if(failure == 1)
                expect_scan_error(error_code::io_error,[&]{projection.open();});
            else
            {
                projection.open();
                expect_scan_error(error_code::internal_error,[&]{projection.open();});
                if(failure == 2)
                    expect_scan_error(error_code::io_error,[&]{(void)projection.next();});
                else
                    CHECK(projection.next().has_value());
            }
            if(failure != 0)
            {
                CHECK(!log->active && log->closes == 1);
                expect_scan_error(error_code::internal_error,[&]{(void)projection.next();});
            }
            // Successful path closes through the derived destructor.
        }
        CHECK(log->opens == 1 && log->closes == 1 && !log->active);
    }
    std::shared_ptr<executor_log> log = std::make_shared<executor_log>();
    {
        filter_executor filter(values_input({},integer_schema(),log),{});
        filter.close();
        filter.close();
        expect_scan_error(error_code::internal_error,[&]{filter.open();});
    }
    CHECK(log->opens == 0 && log->closes == 1);
    expect_scan_error(error_code::internal_error,[]{
        projection_executor projection(values_input({{}}),{0},integer_schema());
        projection.open();
        (void)projection.next();
    });
}

bound_subquery test_subquery()
{
    std::unique_ptr<bound_select> query = std::make_unique<bound_select>();
    query->columns = integer_schema();
    return {std::move(query)};
}

void filter_subqueries_and_mapping()
{
    for(bool in : {false,true})
    {
        std::vector<std::shared_ptr<executor_log>> logs;
        filter_context context;
        context.make_subquery = [&](const bound_select&,const row& input)
        {
            std::shared_ptr<executor_log> log = std::make_shared<executor_log>();
            logs.push_back(log);
            return values_input({input},integer_schema(),log);
        };
        bound_filter predicates;
        if(in)
            predicates.emplace_back(bound_in{filter_column(),test_subquery()});
        else
            predicates.emplace_back(bound_comparison{filter_column(),comparison_operator::equal,test_subquery()});
        filter_executor filter(values_input({{std::int32_t{1}},{std::int32_t{2}},{std::monostate{}}}),std::move(predicates),context);
        CHECK((collect_rows(filter) == std::vector<row>{{std::int32_t{1}},{std::int32_t{2}}}));
        CHECK(logs.size() == 3);
        for(const std::shared_ptr<executor_log>& log : logs)
            CHECK(log->opens == 1 && log->closes == 1 && !log->active);
    }
    for(int kind = 0;kind < 3;++kind)
    {
        filter_context context;
        std::shared_ptr<executor_log> log = std::make_shared<executor_log>();
        context.make_subquery = [kind,log](const bound_select&,const row&)
        {
            if(kind == 0)
                return values_input({},integer_schema(),log);
            if(kind == 1)
                return values_input({{std::int32_t{1}},{std::int32_t{2}}},integer_schema(),log);
            log->fail_row = 0;
            return values_input({{std::int32_t{1}}},integer_schema(),log);
        };
        bound_filter predicates;
        predicates.emplace_back(bound_comparison{filter_column(),comparison_operator::equal,test_subquery()});
        std::shared_ptr<executor_log> outer = std::make_shared<executor_log>();
        filter_executor filter(values_input({{std::monostate{}}},integer_schema(),outer),std::move(predicates),context);
        filter.open();
        if(kind == 0)
        {
            CHECK(!filter.next());
            filter.close();
        }
        else
            expect_scan_error(kind == 1 ? error_code::invalid_argument : error_code::io_error,[&]{(void)filter.next();});
        CHECK(log->closes == 1 && !log->active && !outer->active);
    }
    expect_scan_error(error_code::invalid_argument,[]{
        bound_filter predicates;
        predicates.emplace_back(bound_in{filter_column(),test_subquery()});
        filter_executor filter(values_input({}),std::move(predicates));
    });
    {
        filter_context context;
        context.resolve_column = [](const bound_column& column,const row& input) -> value
        {
            if(column.scope_depth == 1)
                return std::int32_t{2};
            return input.at(column.ordinal + 1); // Source 1 is mapped after source 0.
        };
        bound_column left = filter_column();
        left.source_index = 1;
        bound_column right = filter_column();
        right.scope_depth = 1;
        bound_filter predicates;
        predicates.emplace_back(bound_comparison{left,comparison_operator::equal,right});
        filter_executor filter(values_input({{std::int32_t{99},std::int32_t{2}},
            {std::int32_t{99},std::int32_t{3}}},{{"a",data_type::INT,true},{"b",data_type::INT,true}}),std::move(predicates),context);
        CHECK((collect_rows(filter) == std::vector<row>{{std::int32_t{99},std::int32_t{2}}}));
    }
}

void filter_subquery_boundaries()
{
    // Membership closes the subquery immediately after a match; duplicates do
    // not duplicate outer rows, and an empty set never matches a NULL left side.
    for(bool empty : {false,true})
    {
        std::shared_ptr<executor_log> log = std::make_shared<executor_log>();
        filter_context context;
        context.make_subquery = [empty,log](const bound_select&,const row&)
        {
            return values_input(empty ? std::vector<row>{} :
                std::vector<row>{{std::int32_t{1}},{std::int32_t{1}},{std::monostate{}}},integer_schema(),log);
        };
        bound_filter predicates;
        predicates.emplace_back(bound_in{filter_column(),test_subquery()});
        filter_executor filter(values_input({{empty ? value{std::monostate{}} : value{std::int32_t{1}}}}),std::move(predicates),context);
        CHECK(collect_rows(filter).size() == (empty ? 0 : 1));
        CHECK(log->closes == 1 && log->reads == 1);
    }
    for(int kind = 0;kind < 3;++kind)
    {
        std::shared_ptr<executor_log> log = std::make_shared<executor_log>();
        filter_context context;
        context.make_subquery = [kind,log](const bound_select&,const row&) -> std::unique_ptr<executor>
        {
            if(kind == 0)
                return nullptr;
            if(kind == 1)
                return values_input({},{{"wrong",data_type::VARCHAR,true}},log);
            return values_input({{}},integer_schema(),log);
        };
        bound_filter predicates;
        predicates.emplace_back(bound_comparison{filter_column(),comparison_operator::equal,test_subquery()});
        std::shared_ptr<executor_log> outer = std::make_shared<executor_log>();
        filter_executor filter(values_input({{std::int32_t{1}}},integer_schema(),outer),std::move(predicates),context);
        filter.open();
        expect_scan_error(error_code::internal_error,[&]{(void)filter.next();});
        CHECK(!outer->active && outer->closes == 1);
        if(kind != 0)
            CHECK(!log->active && log->closes == 1);
    }
}

void mutation_rows_and_counts()
{
    scan_fixture fixture;
    table_lease table = fixture.catalog->open_table(fixture.table);
    mutation_service mutations;
    statement_context context;
    context.input_path = "rows.csv";
    context.input_line = 7;
    row first{std::int32_t{1},std::monostate{},0.0};
    row second{std::int32_t{2},std::string("second"),1.25};
    mutation_result inserted = mutations.insert(table,first,context);
    CHECK(inserted.changed && context.completed_rows == 1);
    CHECK(context.phase == statement_phase::between_rows);
    mutation_result other = mutations.insert(table,second,context);
    CHECK(other.changed && context.completed_rows == 2);
    CHECK(table.records().record_count() == 2);
    CHECK(table.codec().decode(table.records().get(inserted.id)) == first);
    CHECK(table.codec().decode(table.records().get(other.id)) == second);

    record_bytes original = table.records().get(inserted.id);
    first[2] = -0.0; // Value equality, including NULL; signed zero must not be rewritten.
    mutation_result unchanged = mutations.update(table,inserted.id,first,context);
    CHECK(!unchanged.changed && unchanged.id == inserted.id);
    CHECK(context.completed_rows == 2 && context.phase == statement_phase::between_rows);
    CHECK(table.records().get(inserted.id) == original);

    first[1] = std::string("changed");
    mutation_result updated = mutations.update(table,inserted.id,first,context);
    CHECK(updated.changed && updated.id == inserted.id && context.completed_rows == 3);
    CHECK(context.phase == statement_phase::between_rows);
    CHECK(table.codec().decode(table.records().get(inserted.id)) == first);
    mutation_result erased = mutations.erase(table,inserted.id,context);
    CHECK(erased.changed && erased.id == inserted.id && context.completed_rows == 4);
    CHECK(context.phase == statement_phase::between_rows);
    CHECK(table.records().record_count() == 1);
    expect_scan_error(error_code::record_not_found,[&]{(void)table.records().get(inserted.id);});
    CHECK(table.codec().decode(table.records().get(other.id)) == second);
    CHECK(context.input_path == "rows.csv" && context.input_line == 7);
}

void mutation_preparation_failures()
{
    scan_fixture fixture;
    table_lease table = fixture.catalog->open_table(fixture.table);
    mutation_service mutations;
    statement_context context;
    row values{std::int32_t{1},std::string("ok"),2.5};
    mutation_result inserted = mutations.insert(table,values,context);
    (void)mutations.insert(table,values,context);
    record_bytes original = table.records().get(inserted.id);
    row invalid = values;
    invalid[1] = std::string(129,'x');
    expect_scan_error(error_code::value_out_of_range,[&]{(void)mutations.insert(table,invalid,context);});
    CHECK(context.phase == statement_phase::preparing && context.completed_rows == 2);
    CHECK(table.records().record_count() == 2);
    context.phase = statement_phase::between_rows;
    expect_scan_error(error_code::value_out_of_range,[&]{(void)mutations.update(table,inserted.id,invalid,context);});
    CHECK(context.phase == statement_phase::preparing && context.completed_rows == 2);
    CHECK(table.records().get(inserted.id) == original);

    (void)mutations.erase(table,inserted.id,context);
    expect_scan_error(error_code::record_not_found,[&]{(void)mutations.erase(table,inserted.id,context);});
    CHECK(context.phase == statement_phase::preparing && context.completed_rows == 3);
    expect_scan_error(error_code::record_not_found,[&]{(void)mutations.update(table,inserted.id,values,context);});
    CHECK(context.phase == statement_phase::preparing && context.completed_rows == 3);
    CHECK(table.records().record_count() == 1);

    record_bytes corrupt = original;
    corrupt[0] |= std::byte{0x80};
    rid damaged = table.records().insert(corrupt);
    expect_scan_error(error_code::invalid_format,[&]{(void)mutations.erase(table,damaged,context);});
    CHECK(context.phase == statement_phase::preparing && context.completed_rows == 3);
    expect_scan_error(error_code::invalid_format,[&]{(void)mutations.update(table,damaged,values,context);});
    CHECK(context.phase == statement_phase::preparing && context.completed_rows == 3);
    CHECK(table.records().get(damaged) == corrupt && table.records().record_count() == 2);
}

void mutation_count_overflow()
{
    scan_fixture fixture;
    table_lease table = fixture.catalog->open_table(fixture.table);
    mutation_service mutations;
    statement_context context;
    row values{std::int32_t{1},std::monostate{},0.0};
    mutation_result inserted = mutations.insert(table,values,context);
    record_bytes original = table.records().get(inserted.id);
    context.completed_rows = std::numeric_limits<std::uint64_t>::max();
    expect_scan_error(error_code::resource_limit,[&]{(void)mutations.insert(table,values,context);});
    CHECK(context.phase == statement_phase::preparing);
    row replacement = values;
    replacement[0] = std::int32_t{2};
    expect_scan_error(error_code::resource_limit,[&]{(void)mutations.update(table,inserted.id,replacement,context);});
    CHECK(context.phase == statement_phase::preparing);
    expect_scan_error(error_code::resource_limit,[&]{(void)mutations.erase(table,inserted.id,context);});
    CHECK(context.phase == statement_phase::preparing);
    CHECK(context.completed_rows == std::numeric_limits<std::uint64_t>::max());
    CHECK(table.records().record_count() == 1 && table.records().get(inserted.id) == original);
    mutation_result unchanged = mutations.update(table,inserted.id,values,context);
    CHECK(!unchanged.changed && context.phase == statement_phase::between_rows);
    CHECK(context.completed_rows == std::numeric_limits<std::uint64_t>::max());
    CHECK(table.records().get(inserted.id) == original);
}

void mutation_storage_failure()
{
    scan_fixture fixture;
    table_lease table = fixture.catalog->open_table(fixture.table);
    mutation_service mutations;
    statement_context context;
    row values{std::int32_t{1},std::string("ok"),2.5};
    mutation_result inserted = mutations.insert(table,values,context);
    std::string path = (fixture.path / "mutation_pinned.db").string();
    fixture.files.create_file(path);
    file_id file = fixture.files.open_file(path);
    std::vector<page_guard> guards;
    for(std::size_t i = 0;i < fixture.buffers.frame_count();++i)
        guards.push_back(fixture.buffers.new_page(file));
    expect_scan_error(error_code::buffer_exhausted,[&]{(void)mutations.insert(table,values,context);});
    // The service preserves the stage reached; it cannot infer rollback from an exception.
    CHECK(context.phase == statement_phase::applying_row && context.completed_rows == 1);
    guards.clear();
    fixture.buffers.close_file(file);
    CHECK(table.records().record_count() == 1);
    CHECK(table.codec().decode(table.records().get(inserted.id)) == values);
    fixture.buffers.check_invariants();
}

void result_spool_rows_and_lifecycle()
{
    result_schema columns{{"id",data_type::INT,false},{"name",data_type::VARCHAR,true},
                          {"score",data_type::FLOAT,true}};
    result_spool spool(columns,{});
    expect_scan_error(error_code::internal_error,[&]{(void)spool.next();});
    row values{std::int32_t{1},std::string(200,'a'),1.5};
    row expected = values;
    spool.append(values);
    values[1] = std::string("changed by caller");
    spool.append({std::int32_t{2},std::monostate{},std::monostate{}});
    spool.seal();
    expect_scan_error(error_code::internal_error,[&]{spool.seal();});
    expect_scan_error(error_code::internal_error,[&]{spool.append(values);});
    std::optional<row> first = spool.next();
    CHECK(first && *first == expected);
    CHECK((spool.next() == row{std::int32_t{2},std::monostate{},std::monostate{}}));
    CHECK(!spool.next() && !spool.next());
    spool.finalize();
    spool.finalize();
    CHECK(*first == expected); // Returned rows survive cleanup of the spool.
    expect_scan_error(error_code::internal_error,[&]{(void)spool.next();});
    expect_scan_error(error_code::internal_error,[&]{spool.seal();});
    expect_scan_error(error_code::internal_error,[&]{spool.append(values);});

    result_spool empty({},spool_options{0});
    empty.seal();
    CHECK(!empty.next() && !empty.next());
    empty.finalize();
    result_spool abandoned(columns,{});
    abandoned.append(expected);
    abandoned.finalize(); // Cleanup is also allowed before sealing.
    expect_scan_error(error_code::internal_error,[&]{abandoned.seal();});
}

void result_spool_validation()
{
    expect_scan_error(error_code::invalid_argument,[]{
        result_spool spool({{"bad",static_cast<data_type>(99),true}},{});
    });
    const std::vector<row> invalid_rows{
        {},
        {std::int32_t{1},0.5,std::string("extra")},
        {std::monostate{},0.5},
        {1.0,0.5},
        {std::int32_t{1},std::int32_t{2}},
        {std::int32_t{1},std::numeric_limits<double>::infinity()},
        {std::int32_t{1},std::numeric_limits<double>::quiet_NaN()}
    };
    for(const row& invalid : invalid_rows)
    {
        result_spool spool({{"id",data_type::INT,false},{"score",data_type::FLOAT,true}},{});
        spool.append({std::int32_t{1},0.5});
        expect_scan_error(error_code::internal_error,[&]{spool.append(invalid);});
        expect_scan_error(error_code::internal_error,[&]{spool.seal();});
        expect_scan_error(error_code::internal_error,[&]{(void)spool.next();});
        expect_scan_error(error_code::internal_error,[&]{spool.append({std::int32_t{2},0.5});});
        spool.finalize();
        spool.finalize();
    }
}

void result_spool_memory_limits()
{
    expect_scan_error(error_code::resource_limit,[]{result_spool spool(integer_schema(),spool_options{0});});
    expect_scan_error(error_code::resource_limit,[]{
        result_spool spool({{std::string(2048,'x'),data_type::INT,true}},spool_options{1024});
    });
    result_spool no_rows({},spool_options{0});
    expect_scan_error(error_code::resource_limit,[&]{no_rows.append({});});
    expect_scan_error(error_code::internal_error,[&]{no_rows.seal();});

    // Even empty rows need outer vector slots. Growth temporarily owns both buffers.
    result_spool growing({},spool_options{5 * sizeof(row)});
    growing.append({});
    growing.append({});
    growing.append({});
    expect_scan_error(error_code::resource_limit,[&]{growing.append({});});
    expect_scan_error(error_code::internal_error,[&]{(void)growing.next();});
    growing.finalize();

    std::size_t schema_bytes = sizeof(result_column) + std::string("id").capacity() + 1;
    result_spool exact(integer_schema(),spool_options{schema_bytes + sizeof(row) + sizeof(value)});
    exact.append({std::int32_t{42}});
    exact.seal();
    CHECK((exact.next() == row{std::int32_t{42}}));
    CHECK(!exact.next());
    result_spool too_small(integer_schema(),spool_options{schema_bytes + sizeof(row) + sizeof(value) - 1});
    expect_scan_error(error_code::resource_limit,[&]{too_small.append({std::int32_t{42}});});

    result_spool strings({{"text",data_type::VARCHAR,true}},spool_options{1024});
    row input{std::string("abc")};
    std::get<std::string>(input[0]).reserve(10000);
    strings.append(input); // Spare capacity in borrowed input is not retained.
    strings.append({std::string("a\0b",3)});
    strings.seal();
    CHECK((strings.next() == row{std::string("abc")}));
    CHECK((strings.next() == row{std::string("a\0b",3)}));
    CHECK(!strings.next());
    result_spool oversized({{"text",data_type::VARCHAR,true}},spool_options{1024});
    oversized.append({std::string("prefix")});
    expect_scan_error(error_code::resource_limit,[&]{oversized.append({std::string(2048,'x')});});
    expect_scan_error(error_code::internal_error,[&]{oversized.seal();});
    expect_scan_error(error_code::internal_error,[&]{(void)oversized.next();});
}

void result_spool_moves()
{
    result_spool building(integer_schema(),{});
    building.append({std::int32_t{1}});
    result_spool destination(std::move(building));
    expect_scan_error(error_code::internal_error,[&]{building.append({std::int32_t{99}});});
    expect_scan_error(error_code::internal_error,[&]{building.seal();});
    expect_scan_error(error_code::internal_error,[&]{(void)building.next();});
    expect_scan_error(error_code::internal_error,[&]{building.finalize();});
    destination.append({std::int32_t{2}});
    destination.seal();
    CHECK((destination.next() == row{std::int32_t{1}}));
    result_spool reading(std::move(destination));
    CHECK((reading.next() == row{std::int32_t{2}}));
    CHECK(!reading.next());
    result_spool exhausted(std::move(reading));
    CHECK(!exhausted.next() && !exhausted.next());
    exhausted.finalize();
    result_spool finalized(std::move(exhausted));
    finalized.finalize();
    expect_scan_error(error_code::internal_error,[&]{(void)finalized.next();});

    result_spool failed({},spool_options{0});
    expect_scan_error(error_code::resource_limit,[&]{failed.append({});});
    result_spool still_failed(std::move(failed));
    expect_scan_error(error_code::internal_error,[&]{still_failed.seal();});
    still_failed.finalize();
}

rid spool_id(page_id page,slot_id slot)
{
    rid id;
    id.pid = page;
    id.sid = slot;
    return id;
}

void rid_spool_order_and_lifecycle()
{
    rid_spool spool({});
    expect_scan_error(error_code::internal_error,[&]{(void)spool.next();});
    const std::vector<rid> input{spool_id(9,0),spool_id(2,7),spool_id(2,0),spool_id(9,0),
        spool_id(invalid_page_id - 1,invalid_slot_id - 1),spool_id(2,7)};
    for(rid id : input)
        spool.append(id);
    spool.seal_sorted_unique();
    expect_scan_error(error_code::internal_error,[&]{spool.seal_sorted_unique();});
    expect_scan_error(error_code::internal_error,[&]{spool.append(spool_id(2,1));});
    const std::vector<rid> expected{spool_id(2,0),spool_id(2,7),spool_id(9,0),
        spool_id(invalid_page_id - 1,invalid_slot_id - 1)};
    for(rid id : expected)
    {
        std::optional<rid> actual = spool.next();
        CHECK(actual && *actual == id);
    }
    CHECK(!spool.next() && !spool.next());
    spool.finalize();
    spool.finalize();
    expect_scan_error(error_code::internal_error,[&]{(void)spool.next();});
    expect_scan_error(error_code::internal_error,[&]{spool.append(spool_id(2,0));});
    expect_scan_error(error_code::internal_error,[&]{spool.seal_sorted_unique();});

    rid_spool empty(spool_options{0});
    empty.seal_sorted_unique();
    CHECK(!empty.next() && !empty.next());
    empty.finalize();
    rid_spool abandoned({});
    abandoned.append(spool_id(2,0));
    abandoned.finalize();
    expect_scan_error(error_code::internal_error,[&]{abandoned.seal_sorted_unique();});
}

void rid_spool_validation_and_limits()
{
    const std::vector<rid> invalid{rid{},spool_id(0,0),spool_id(1,0),
        spool_id(invalid_page_id,0),spool_id(2,invalid_slot_id)};
    for(rid id : invalid)
    {
        rid_spool spool({});
        spool.append(spool_id(2,0));
        expect_scan_error(error_code::invalid_rid,[&]{spool.append(id);});
        expect_scan_error(error_code::internal_error,[&]{spool.seal_sorted_unique();});
        expect_scan_error(error_code::internal_error,[&]{(void)spool.next();});
        expect_scan_error(error_code::internal_error,[&]{spool.append(spool_id(2,1));});
        spool.finalize();
    }
    for(std::size_t limit : {std::size_t{0},sizeof(rid) - 1})
    {
        rid_spool spool(spool_options{limit});
        expect_scan_error(error_code::resource_limit,[&]{spool.append(spool_id(2,0));});
        expect_scan_error(error_code::internal_error,[&]{spool.seal_sorted_unique();});
    }
    rid_spool exact(spool_options{sizeof(rid)});
    exact.append(spool_id(2,0));
    exact.seal_sorted_unique();
    CHECK(exact.next() == spool_id(2,0));
    CHECK(!exact.next());
    rid_spool duplicates(spool_options{sizeof(rid)});
    duplicates.append(spool_id(2,0));
    // Duplicates occupy storage until sealing; they cannot bypass the budget.
    expect_scan_error(error_code::resource_limit,[&]{duplicates.append(spool_id(2,0));});
    expect_scan_error(error_code::internal_error,[&]{duplicates.seal_sorted_unique();});
    rid_spool growth(spool_options{5 * sizeof(rid)});
    growth.append(spool_id(2,2));
    growth.append(spool_id(2,1));
    growth.append(spool_id(2,0));
    // A fourth slot needs both the old and new allocation during growth.
    expect_scan_error(error_code::resource_limit,[&]{growth.append(spool_id(2,3));});
    expect_scan_error(error_code::internal_error,[&]{growth.seal_sorted_unique();});
    growth.finalize();
}

void rid_spool_moves()
{
    rid_spool original({});
    original.append(spool_id(3,0));
    original.append(spool_id(2,0));
    rid_spool building(std::move(original));
    expect_scan_error(error_code::internal_error,[&]{original.append(spool_id(2,0));});
    expect_scan_error(error_code::internal_error,[&]{original.seal_sorted_unique();});
    expect_scan_error(error_code::internal_error,[&]{(void)original.next();});
    expect_scan_error(error_code::internal_error,[&]{original.finalize();});
    building.append(spool_id(2,0));
    building.seal_sorted_unique();
    CHECK(building.next() == spool_id(2,0));
    rid_spool reading(std::move(building));
    CHECK(reading.next() == spool_id(3,0));
    CHECK(!reading.next());
    rid_spool exhausted(std::move(reading));
    CHECK(!exhausted.next());
    exhausted.finalize();
    rid_spool finalized(std::move(exhausted));
    finalized.finalize();
    expect_scan_error(error_code::internal_error,[&]{(void)finalized.next();});
    rid_spool failed({});
    expect_scan_error(error_code::invalid_rid,[&]{failed.append(rid{});});
    rid_spool still_failed(std::move(failed));
    expect_scan_error(error_code::internal_error,[&]{still_failed.seal_sorted_unique();});
    still_failed.finalize();
}

void rid_spool_delete_targets()
{
    scan_fixture fixture;
    {
        table_lease table = fixture.catalog->open_table(fixture.table);
        for(std::int32_t i = 0;i < 150;++i)
            (void)table.records().insert(table.codec().encode({i,std::string("item"),double(i)}));
        statement_context context;
        mutation_service mutations;
        rid_spool limited(spool_options{0});
        expect_scan_error(error_code::resource_limit,[&]{
            record_scan scan = table.records().scan();
            while(std::optional<scan_item> item = scan.next())
                limited.append(item->id);
        });
        CHECK(context.completed_rows == 0 && table.records().record_count() == 150);
        rid_spool targets({});
        {
            record_scan scan = table.records().scan();
            while(std::optional<scan_item> item = scan.next())
            {
                row values = table.codec().decode(item->bytes);
                if(std::get<std::int32_t>(values[0]) % 2 == 0)
                {
                    targets.append(item->id);
                    targets.append(item->id);
                }
            }
        } // End scanning before any mutation.
        targets.seal_sorted_unique();
        while(std::optional<rid> id = targets.next())
            CHECK(mutations.erase(table,*id,context).changed);
        targets.finalize();
        CHECK(context.completed_rows == 75 && table.records().record_count() == 75);
        record_scan remaining = table.records().scan();
        std::size_t count = 0;
        while(std::optional<scan_item> item = remaining.next())
        {
            row values = table.codec().decode(item->bytes);
            CHECK(std::get<std::int32_t>(values[0]) % 2 == 1);
            ++count;
        }
        CHECK(count == 75);
    }
    fixture.buffers.check_invariants();
    fixture.catalog->close();
}

void scan_filter_projection_pipeline()
{
    scan_fixture fixture;
    {
        table_lease table = fixture.catalog->open_table(fixture.table);
        for(std::int32_t i = 0;i < 100;++i)
            (void)table.records().insert(table.codec().encode({i,std::string("item"),double(i)}));
    }
    node_ptr<statement> ast = parser{}.parse_one("SELECT name,id FROM items WHERE id >= 98;");
    bound_statement statement = binder{}.bind(*ast,*fixture.catalog);
    bound_select query = std::move(std::get<bound_select>(statement));
    std::unique_ptr<executor> scan = std::make_unique<seq_scan_executor>(*fixture.catalog,query.tables[0]);
    std::unique_ptr<executor> filter = std::make_unique<filter_executor>(std::move(scan),std::move(query.where));
    projection_executor projection(std::move(filter),{1,0},std::move(query.columns));
    result_spool spool(projection.schema(),{});
    projection.open();
    while(std::optional<row> input = projection.next())
        spool.append(*input);
    projection.close();
    fixture.catalog->close();
    spool.seal();
    CHECK((spool.next() == row{std::string("item"),std::int32_t{98}}));
    CHECK((spool.next() == row{std::string("item"),std::int32_t{99}}));
    CHECK(!spool.next());
    spool.finalize();
}

}

int main()
{
    try
    {
        literal_boundaries();
        parsed_literals_own_values();
        statement_binding();
        seq_scan_lifecycle();
        seq_scan_rows_and_cleanup();
        seq_scan_decode_failure();
        seq_scan_read_failure();
        seq_scan_primary_key_schema();
        filter_predicates();
        filter_like();
        projection_rows();
        wrapper_validation_and_lifecycle();
        filter_subqueries_and_mapping();
        filter_subquery_boundaries();
        mutation_rows_and_counts();
        mutation_preparation_failures();
        mutation_count_overflow();
        mutation_storage_failure();
        result_spool_rows_and_lifecycle();
        result_spool_validation();
        result_spool_memory_limits();
        result_spool_moves();
        rid_spool_order_and_lifecycle();
        rid_spool_validation_and_limits();
        rid_spool_moves();
        rid_spool_delete_targets();
        scan_filter_projection_pipeline();
        std::cout << "execution binding, pipeline, mutation and spool tests passed\n";
        return 0;
    }
    catch(const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
