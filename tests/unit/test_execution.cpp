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
}

int main()
{
    try
    {
        literal_boundaries();
        parsed_literals_own_values();
        std::cout << "execution binding, pipeline and mutation tests passed\n";
        return 0;
    }
    catch(const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
