#pragma once

#include <db/parser/ast.h>
#include <cstddef>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

namespace db
{

// ---------- Input boundary ----------

class statement_reader
{
private:
    enum class lexical_state
    {
        normal,
        quoted_string,
        comment
    };

    enum class reader_state
    {
        active,
        exhausted,
        failed
    };

    std::istream& input_;
    std::size_t offset_ = 0;
    std::string line_;
    std::string pending_;
    lexical_state lexical_state_ = lexical_state::normal;
    bool comment_has_content_ = false;
    reader_state state_ = reader_state::active;

    // true: continue collecting; false: a statement is ready or input has ended.
    bool read_next_token();

    statement_reader(const statement_reader&) = delete;
    statement_reader& operator=(const statement_reader&) = delete;
    statement_reader(statement_reader&&) = delete;
    statement_reader& operator=(statement_reader&&) = delete;
public:
    // Borrow input for this reader's lifetime; construction performs no reads.
    explicit statement_reader(std::istream& input) noexcept;

    // Owned, semicolon-terminated SQL; nullopt means normal EOF or standalone exit.
    // Unfinished input raises syntax_error; a stream failure raises io_error.
    [[nodiscard]] std::optional<std::string> next();
};

class parser
{
public:
    // Exactly one complete SQL statement; borrow sql only until return.
    // Success owns all text/subtrees; syntax_error includes one-based line/column.
    // All SQL.g4 statements are converted; binding and execution happen separately.
    [[nodiscard]] node_ptr<statement> parse_one(std::string_view sql) const;
};

} // namespace db
