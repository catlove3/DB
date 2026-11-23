#include <db/execution/execution.h>
#include <db/parser/parser.h>
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace
{
using namespace db;

#define CHECK(condition) \
    do { if(!(condition)) throw std::runtime_error(std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while(false)


template<class Operation>
void expect_error(error_code code,Operation operation)
{
    try
    {
        operation();
        throw std::runtime_error("expected formatter error");
    }
    catch(const db_error& error)
    {
        CHECK(error.code() == code);
    }
}


statement_outcome make_query(result_schema columns,const std::vector<row>& values)
{
    result_spool rows(columns,{});

    for(const row& input : values)
        rows.append(input);

    rows.seal();

    return statement_result{query_result{std::move(columns),std::move(rows)}};
}


void batch_results()
{
    std::ostringstream output;
    statement_outcome command = statement_result{command_result{}};
    statement_outcome zero = statement_result{affected_rows_result{0}};
    statement_outcome large = statement_result{affected_rows_result{std::numeric_limits<std::uint64_t>::max()}};

    write_batch(output,command);
    write_batch(output,zero);
    write_batch(output,large);
    CHECK(output.str() == "@\nrows\n0\n@\nrows\n18446744073709551615\n@\n");

    result_schema columns{{"id",data_type::INT,false},{"text",data_type::VARCHAR,true},{"score",data_type::FLOAT,true}};
    statement_outcome result = make_query(columns,{
        {std::int32_t{7},std::string("hello"),2.5},
        {std::int32_t{-3},std::monostate{},-0.0},
        {std::int32_t{0},std::string("NULL"),std::monostate{}},
        {std::int32_t{8},std::string(),3.9},
        {std::int32_t{9},std::string("a,\"b\"\n@"),2.0}
    });
    output.str("");

    write_batch(output,result);
    CHECK(output.str() == "id,text,score\n7,hello,2.50\n-3,NULL,-0.00\n0,\"NULL\",NULL\n"
        "8,\"\",3.90\n9,\"a,\"\"b\"\"\n@\",2.00\n@\n");

    query_result& query = std::get<query_result>(std::get<statement_result>(result));
    expect_error(error_code::internal_error,[&]{(void)query.rows.next();});
    std::ostringstream repeated;
    expect_error(error_code::internal_error,[&]{write_batch(repeated,result);});
    CHECK(repeated.str().empty());

    statement_outcome empty = make_query(columns,{});
    std::ostringstream no_rows;
    write_batch(no_rows,empty);
    CHECK(no_rows.str() == "id,text,score\n@\n");

    statement_outcome marker = make_query({{"value",data_type::VARCHAR,false}},{{std::string("@")}});
    std::ostringstream escaped;
    write_batch(escaped,marker);
    CHECK(escaped.str() == "value\n\"@\"\n@\n");
}


void error_results()
{
    for(int i = 0;i <= static_cast<int>(error_code::internal_error);++i)
    {
        failure_info failure;
        failure.code = static_cast<error_code>(i);
        failure.message = "secret primary foreign duplicate\n@\n";
        failure.context.path = "/private/path";
        failure.completed_rows = 19;
        failure.fatal = i % 2 == 0;
        statement_outcome result = failure;
        std::ostringstream output;

        write_batch(output,result);
        std::string text = output.str();
        CHECK(text.substr(0,7) == "!ERROR\n" && text.substr(text.size() - 3) == "\n@\n");
        CHECK(text.find("secret") == std::string::npos && text.find("/private") == std::string::npos);
        CHECK(text.find("rows") == std::string::npos);

        if(failure.code == error_code::duplicate_key)
            CHECK(text == "!ERROR\nduplicate key\n@\n");
        if(failure.code == error_code::foreign_key_violation)
            CHECK(text == "!ERROR\nforeign constraint violation\n@\n");
        if(failure.code == error_code::primary_key_definition)
            CHECK(text == "!ERROR\nprimary constraint definition invalid\n@\n");
    }
}


column_schema described_column(column_id id,const std::string& name,data_type type)
{
    column_schema column;
    column.id = id;
    column.name = name;
    column.type = type;

    return column;
}


describe_result described_table()
{
    describe_result result;
    result.table.id = 10;
    result.table.name = "child";
    result.table.columns = {described_column(7,"id",data_type::INT),
        described_column(42,"name",data_type::VARCHAR),described_column(99,"parent_id",data_type::INT),
        described_column(100,"score",data_type::FLOAT)};
    result.table.columns[1].max_length = 12;
    result.table.columns[1].has_default = true;
    result.table.columns[1].default_value = std::string("NULL");
    result.table.columns[3].declared_nullable = false;
    result.table.columns[3].has_default = true;
    result.table.columns[3].default_value = 2.5;
    result.table.primary_key = primary_key_schema{1,"pk_child",{7},2};
    result.table.foreign_keys = {{3,"fk_parent",{99},20,{5},4},{5,"fk_self",{99},10,{7},6}};

    table_schema parent;
    parent.id = 20;
    parent.name = "parent";
    parent.columns = {described_column(5,"parent_key",data_type::INT)};
    result.referenced_tables.push_back(parent);

    index_schema index;
    index.name = "hidden_pk";
    index.columns = {7};
    index.origin = index_origin::primary_key;
    result.table.indexes.push_back(index);
    index.name = "hidden_fk";
    index.columns = {99};
    index.origin = index_origin::foreign_key;
    result.table.indexes.push_back(index);
    index.name = "uq_parent";
    index.origin = index_origin::unique;
    result.table.indexes.push_back(index);
    index.name = "idx_pair";
    index.columns = {99,7};
    index.origin = index_origin::explicit_index;
    result.table.indexes.push_back(index);

    return result;
}


void description_results()
{
    statement_outcome result = statement_result{described_table()};
    std::ostringstream output;

    write_batch(output,result);
    CHECK(output.str() == "Field,Type,Null,Default\nid,INT,NO,NULL\nname,VARCHAR(12),YES,\"NULL\"\n"
        "parent_id,INT,YES,NULL\nscore,FLOAT,NO,2.50\n\nPRIMARY KEY pk_child(id);\n"
        "FOREIGN KEY fk_parent(parent_id) REFERENCES parent(parent_key);\n"
        "FOREIGN KEY fk_self(parent_id) REFERENCES child(id);\n"
        "UNIQUE uq_parent(parent_id);\nINDEX idx_pair(parent_id, id);\n@\n");

    describe_result invalid = described_table();
    invalid.referenced_tables.clear();
    statement_outcome missing = statement_result{std::move(invalid)};
    std::ostringstream rejected;
    expect_error(error_code::internal_error,[&]{write_batch(rejected,missing);});
    CHECK(rejected.str().empty());
}


void interactive_results()
{
    statement_outcome result = make_query({{"id",data_type::INT,false}},{{std::int32_t{1}}});
    std::ostringstream output;

    write_interactive(output,result);
    CHECK(output.str() == "+--------------+\n| id           |\n+--------------+\n"
        "| 1            |\n+--------------+\n1 row in set\n");

    statement_outcome empty = make_query({{"id",data_type::INT,false}},{});
    statement_outcome command = statement_result{command_result{}};
    statement_outcome changed = statement_result{affected_rows_result{2}};
    failure_info failure;
    failure.code = error_code::io_error;
    statement_outcome error = failure;

    write_interactive(output,empty);
    write_interactive(output,command);
    write_interactive(output,changed);
    write_interactive(output,error);
    CHECK(output.str().find("0 rows in set\nQuery OK\n2 rows affected\nERROR: storage I/O failure (fatal)\n") != std::string::npos);
    CHECK(output.str().find("@") == std::string::npos);

    statement_outcome controls = make_query({{"text",data_type::VARCHAR,false}},
        {{std::string("abcdefghijklmnopqrstuvwx")},{std::string("\x1b[31m\n")}});
    std::ostringstream wrapped;
    write_interactive(wrapped,controls);
    CHECK(wrapped.str().find("| abcdefghijkl |\n| mnopqrstuvwx |") != std::string::npos);
    CHECK(wrapped.str().find("\\x1b[31m\\n") != std::string::npos);
    CHECK(wrapped.str().find('\x1b') == std::string::npos);
}


class test_buffer : public std::stringbuf
{
public:
    std::size_t remaining = std::numeric_limits<std::size_t>::max();
    bool throw_write = false;
    bool fail_flush = false;
    int flushes = 0;

    std::streamsize xsputn(const char * text,std::streamsize size) override
    {
        if(throw_write)
            throw std::runtime_error("injected stream failure");

        std::size_t count = std::min(remaining,static_cast<std::size_t>(size));
        remaining -= count;

        return std::stringbuf::xsputn(text,static_cast<std::streamsize>(count));
    }

    int sync() override
    {
        ++flushes;

        return fail_flush ? -1 : std::stringbuf::sync();
    }
};


class comma_locale : public std::numpunct<char>
{
protected:
    char do_decimal_point() const override
    {
        return ',';
    }
};


void stream_state_and_failures()
{
    test_buffer buffer;
    test_buffer tied_buffer;
    std::ostream output(&buffer);
    std::ostream tied(&tied_buffer);
    output.imbue(std::locale(std::locale::classic(),new comma_locale));
    output.setf(std::ios_base::hex,std::ios_base::basefield);
    output.setf(std::ios_base::unitbuf);
    output.precision(9);
    output.width(30);
    output.fill('#');
    output.tie(&tied);
    std::ios_base::fmtflags flags = output.flags();
    statement_outcome result = make_query({{"score",data_type::FLOAT,false}},{{3.9}});

    write_batch(output,result);
    CHECK(buffer.str() == "score\n3.90\n@\n" && buffer.flushes == 1 && tied_buffer.flushes == 0);
    CHECK(output.flags() == flags && output.precision() == 9 && output.width() == 30 && output.fill() == '#');
    CHECK(output.tie() == &tied && std::use_facet<std::numpunct<char>>(output.getloc()).decimal_point() == ',');

    for(bool throwing : {false,true})
    {
        for(int kind = 0;kind < 4;++kind)
        {
            test_buffer failed_buffer;
            std::ostream failed_output(&failed_buffer);
            failed_buffer.remaining = kind == 0 ? 3 : std::numeric_limits<std::size_t>::max();
            failed_buffer.throw_write = kind == 1;
            failed_buffer.fail_flush = kind == 2;

            if(throwing)
                failed_output.exceptions(std::ios_base::badbit | std::ios_base::failbit);

            if(kind == 3)
            {
                try { failed_output.setstate(std::ios_base::badbit); }
                catch(const std::ios_base::failure&) {}
            }

            statement_outcome failure = make_query({{"id",data_type::INT,false}},{{std::int32_t{1}}});
            expect_error(error_code::io_error,[&]{write_batch(failed_output,failure);});
            CHECK(failed_buffer.str().find("!ERROR") == std::string::npos);

            if(kind != 2)
                CHECK(failed_buffer.str().find('@') == std::string::npos);

            query_result& query = std::get<query_result>(std::get<statement_result>(failure));
            expect_error(error_code::internal_error,[&]{(void)query.rows.next();});
        }
    }

    statement_outcome mismatch = make_query({{"id",data_type::INT,false}},{});
    std::get<query_result>(std::get<statement_result>(mismatch)).columns[0].label = "wrong";
    std::ostringstream invalid;
    expect_error(error_code::internal_error,[&]{write_batch(invalid,mismatch);});
    CHECK(invalid.str().empty());
}


void mvp_output()
{
    std::string pattern = (std::filesystem::temp_directory_path() / "idbs_formatter_XXXXXX").string();
    char * directory = ::mkdtemp(pattern.data());
    CHECK(directory);
    std::filesystem::path path = directory;

    try
    {
        engine_options options;
        options.data_root = path;
        options.buffer_frames = 3;
        engine::initialize(options);
        engine database(options);
        std::filesystem::path examples = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "examples";
        std::ifstream sql(examples / "mvp.sql");
        std::ifstream expected(examples / "mvp.expected");
        CHECK(sql && expected);
        statement_reader reader(sql);
        std::ostringstream output;

        while(std::optional<std::string> statement = reader.next())
        {
            statement_outcome outcome = database.execute_sql(*statement);
            write_batch(output,outcome);
        }

        std::string wanted((std::istreambuf_iterator<char>(expected)),std::istreambuf_iterator<char>());
        CHECK(output.str() == wanted);
        database.shutdown();
    }
    catch(...)
    {
        std::filesystem::remove_all(path);
        throw;
    }

    std::filesystem::remove_all(path);
}

} // namespace


int main()
{
    try
    {
        batch_results();
        error_results();
        description_results();
        interactive_results();
        stream_state_and_failures();
        mvp_output();

        std::cout << "formatter tests passed\n";
        return 0;
    }
    catch(const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
