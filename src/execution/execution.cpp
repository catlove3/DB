#include <db/execution/execution.h>
#include <db/common/bloom_filter.h>
#include <db/parser/parser.h>
#include <cmath>
#include <limits>
#include <algorithm>
#include <queue>
#include <utility>
#include <db/storage/buffer_pool.h>
#include <db/storage/file_manager.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <iomanip>
#include <locale>
#include <ostream>
#include <set>
#include <sstream>

namespace db
{

namespace
{

// Bind owned AST nodes to catalog snapshots without opening table records.
// Keep parent results in local variables while dispatching child nodes.
class binding_visitor final : public ast_visitor
{
private:
    struct query_scope
    {
        std::vector<bound_table> tables;
    };

    struct bound_type
    {
        data_type type = data_type::INT;
        std::uint32_t max_length = 0;
    };

    struct wildcard_result {};
    struct not_null_result {};
    struct unique_result
    {
        bound_index_definition definition;
    };

    // Publish the exact alternative, e.g. emplace<bound_statement>(...).
    // monostate means no result; SQL NULL is a monostate inside value.
    using node_result = std::variant<
        std::monostate, bound_statement, value, bound_column,
        bound_subquery, std::vector<value>, bound_aggregate,
        wildcard_result, bound_predicate, bound_order, bound_limit,
        bound_type, not_null_result, column_definition,
        bound_index_definition, bound_primary_key_definition,
        bound_foreign_key_definition, unique_result
    >;

    const database_manager& catalog_;
    // Outermost scope first; back() is the current query's FROM tables.
    std::vector<query_scope> scopes_;
    node_result result_;

    // CREATE TABLE builds all columns before binding constraints. Its temporary
    // schema has unallocated IDs; ALTER uses an existing table snapshot.
    std::optional<bound_table> definition_table_;

public:
    explicit binding_visitor(const database_manager& catalog)
        : catalog_(catalog) {}

    // A child visitor inherits outer scopes, then adds its own query scope.
    binding_visitor(const database_manager& catalog,
                    const std::vector<query_scope>& outer_scopes)
        : catalog_(catalog),
          scopes_(outer_scopes) {}

    // Move out the statement and reset result_; reject absent/wrong results.
    bound_statement take_result();

    // ---------- Database and simple commands ----------

    void visit(const create_database_statement& node) override;
    void visit(const drop_database_statement& node) override;
    void visit(const use_database_statement& node) override;
    void visit(const show_databases_statement& node) override;
    void visit(const show_tables_statement& node) override;
    void visit(const show_indexes_statement& node) override;
    void visit(const noop_statement& node) override;

    // ---------- Tables and data operations ----------

    void visit(const create_table_statement& node) override;
    void visit(const drop_table_statement& node) override;
    void visit(const describe_table_statement& node) override;
    void visit(const insert_statement& node) override;
    void visit(const select_statement& node) override;
    void visit(const update_statement& node) override;
    void visit(const delete_statement& node) override;
    void visit(const load_statement& node) override;

    // ---------- ALTER TABLE ----------

    void visit(const add_key_statement& node) override;
    void visit(const drop_index_statement& node) override;
    void visit(const drop_primary_key_statement& node) override;
    void visit(const drop_foreign_key_statement& node) override;

    // ---------- Literals: reuse binder::bind_literal ----------

    void visit(const integer_literal& node) override;
    void visit(const floating_literal& node) override;
    void visit(const string_literal& node) override;
    void visit(const null_literal& node) override;

    // ---------- Expressions ----------

    void visit(const column_expression& node) override;
    void visit(const wildcard_expression& node) override;
    void visit(const subquery_expression& node) override;
    void visit(const value_list_expression& node) override;

    // ---------- Aggregates ----------

    void visit(const count_expression& node) override;
    void visit(const average_expression& node) override;
    void visit(const maximum_expression& node) override;
    void visit(const minimum_expression& node) override;
    void visit(const sum_expression& node) override;

    // ---------- Predicates ----------

    void visit(const equal_predicate& node) override;
    void visit(const not_equal_predicate& node) override;
    void visit(const less_predicate& node) override;
    void visit(const less_equal_predicate& node) override;
    void visit(const greater_predicate& node) override;
    void visit(const greater_equal_predicate& node) override;
    void visit(const is_null_predicate& node) override;
    void visit(const is_not_null_predicate& node) override;
    void visit(const in_predicate& node) override;
    void visit(const like_predicate& node) override;

    // ---------- Query clauses ----------

    void visit(const ascending_order& node) override;
    void visit(const descending_order& node) override;
    void visit(const limit_clause& node) override;

    // ---------- Column types and attributes ----------

    void visit(const integer_type& node) override;
    void visit(const floating_type& node) override;
    void visit(const date_type& node) override;
    void visit(const varchar_type& node) override;
    void visit(const not_null_attribute& node) override;
    void visit(const default_attribute& node) override;
    void visit(const column_declaration& node) override;

    // ---------- Index and constraint definitions ----------

    void visit(const index_declaration& node) override;
    void visit(const primary_key_declaration& node) override;
    void visit(const foreign_key_declaration& node) override;
    void visit(const unique_declaration& node) override;

private:
    // Clear result_, dispatch with accept(), move out and clear again.
    // A visitor is discarded after a binding error; do not reuse partial state.
    node_result dispatch(const ast_node& node);

    // Dispatch, check the alternative, then move out T. Define this template
    // in this translation unit before its first use.
    template<class T>
    T bind_node(const ast_node& node);

    // ---------- Name resolution ----------

    database_id require_database(source_position position) const;
    database_id resolve_database(const sql_name& name) const;
    bound_table resolve_table(const sql_name& name) const;

    // Resolve nearest scope first; fill source_index and scope_depth.
    // Ambiguity in that scope is an error, not a reason to search outer scopes.
    bound_column resolve_column(const column_reference& reference) const;
    std::size_t resolve_table_column(const table_schema& table,
                                     const sql_name& name) const;
    std::vector<std::size_t> resolve_key_columns(
        const table_schema& table, const std::vector<sql_name>& names) const;

    // ---------- Expressions and conditions ----------

    bound_operand bind_operand(const expression& node);
    bound_filter bind_conditions(const node_list<predicate>& conditions);
    bound_comparison bind_comparison(const comparison_predicate& node,
                                     comparison_operator operation);
    bound_aggregate bind_aggregate(const aggregate_expression& node,
                                   aggregate_function function);
    bound_selector bind_selector(const expression& node);

    // Bind using a separate visitor with inherited scopes_; require one column.
    bound_subquery bind_subquery(const select_statement& node);
    std::vector<bound_selector> expand_wildcard() const;
    result_column describe_selector(const bound_selector& selector) const;

    // ---------- Semantic validation ----------

    void validate_value(value& input, data_type expected_type,
                        std::uint32_t max_length, bool nullable,
                        source_position position) const;
    void validate_comparison(const bound_column& left,
                             bound_operand& right,
                             source_position position) const;
    void validate_grouping(const bound_select& query,
                           source_position position) const;
    void validate_key_name(const std::optional<sql_name>& name,bool index) const;
    void validate_foreign_key(const bound_foreign_key_definition& definition,
                              source_position position) const;

    // LIMIT/OFFSET and VARCHAR widths are not int32-valued literals.
    std::uint64_t parse_unsigned_count(const integer_literal& node) const;

    [[noreturn]] void fail(error_code code, const std::string& message,
                          source_position position) const;
};


bound_statement binding_visitor::take_result()
{
    bound_statement * res = std::get_if<bound_statement>(&result_);

    if(res == nullptr)
        throw db_error(
            error_code::internal_error,
            "binding visitor has no statement result"
        );

    bound_statement statement = std::move(*res);
    result_.emplace<std::monostate>();

    return statement;
}

binding_visitor::node_result binding_visitor::dispatch(const ast_node& node)
{
    result_.emplace<std::monostate>();
    node.accept(*this);
    if(std::holds_alternative<std::monostate>(result_))
        fail(error_code::internal_error,"node produced no binding result",node.position);
    node_result result = std::move(result_);
    result_.emplace<std::monostate>();
    return result;
}

template<class T>
T binding_visitor::bind_node(const ast_node& node)
{
    node_result result = dispatch(node);
    T * typed = std::get_if<T>(&result);
    if(typed == nullptr)
        fail(error_code::internal_error,"unexpected binding result",node.position);
    return std::move(*typed);
}

void binding_visitor::fail(error_code code,const std::string& message,source_position position) const
{
    error_context context;
    context.operation = "bind";
    context.line = position.line;
    context.column = position.column;
    throw db_error(code,message,context);
}

database_id binding_visitor::require_database(source_position position) const
{
    std::optional<database_id> id = catalog_.current_database();
    if(!id)
        fail(error_code::no_database,"no database selected",position);
    return *id;
}

database_id binding_visitor::resolve_database(const sql_name& name) const
{
    for(const database_info& database : catalog_.list_databases())
        if(database.name == name.text)
            return database.id;
    fail(error_code::object_not_found,"database does not exist: " + name.text,name.position);
}

bound_table binding_visitor::resolve_table(const sql_name& name) const
{
    database_id database = require_database(name.position);
    for(const table_info& table : catalog_.list_tables())
        if(table.name == name.text)
            return {database,catalog_.describe_table(table.id)};
    fail(error_code::object_not_found,"table does not exist: " + name.text,name.position);
}

bool column_nullable(const table_schema& table,const column_schema& column)
{
    if(table.primary_key)
        for(column_id id : table.primary_key->columns)
            if(id == column.id)
                return false;
    return column.declared_nullable;
}

bound_column binding_visitor::resolve_column(const column_reference& reference) const
{
    for(std::size_t depth = 0;depth < scopes_.size();++depth)
    {
        const query_scope& scope = scopes_[scopes_.size() - depth - 1];
        std::optional<bound_column> result;
        bool qualifier_found = false;
        for(std::size_t source = 0;source < scope.tables.size();++source)
        {
            const table_schema& table = scope.tables[source].schema;
            if(reference.table && reference.table->text != table.name)
                continue;
            if(reference.table)
                qualifier_found = true;
            for(std::size_t i = 0;i < table.columns.size();++i)
            {
                const column_schema& column = table.columns[i];
                if(column.name != reference.column.text)
                    continue;
                if(result)
                    fail(error_code::ambiguous_column,"ambiguous column: " + column.name,reference.column.position);
                result = bound_column{table.id,i,column.type,column_nullable(table,column),source,depth};
            }
        }
        if(result)
            return *result;
        // A local qualifier shadows the same table name in outer queries.
        if(qualifier_found)
            break;
    }
    fail(error_code::object_not_found,"column does not exist: " + reference.column.text,reference.column.position);
}

std::size_t binding_visitor::resolve_table_column(const table_schema& table,const sql_name& name) const
{
    for(std::size_t i = 0;i < table.columns.size();++i)
        if(table.columns[i].name == name.text)
            return i;
    fail(error_code::object_not_found,"column does not exist: " + name.text,name.position);
}

std::vector<std::size_t> binding_visitor::resolve_key_columns(
    const table_schema& table,const std::vector<sql_name>& names) const
{
    if(names.empty())
        fail(error_code::invalid_argument,"empty key",{});
    std::vector<std::size_t> columns;
    for(const sql_name& name : names)
    {
        std::size_t ordinal = resolve_table_column(table,name);
        if(std::find(columns.begin(),columns.end(),ordinal) != columns.end())
            fail(error_code::invalid_argument,"duplicate key column: " + name.text,name.position);
        columns.push_back(ordinal);
    }
    return columns;
}

void binding_visitor::validate_value(value& input,data_type expected_type,
    std::uint32_t max_length,bool nullable,source_position position) const
{
    if(std::holds_alternative<std::monostate>(input))
    {
        if(!nullable)
            fail(error_code::not_null_violation,"NULL in a non-null column",position);
        return;
    }
    if(expected_type == data_type::DATE)
    {
        if(const std::string * text = std::get_if<std::string>(&input))
        {
            std::optional<date_value> parsed = parse_date(*text);
            if(!parsed)
                fail(error_code::value_out_of_range,"invalid date literal",position);
            input = *parsed;
            return;
        }
        if(const date_value * d = std::get_if<date_value>(&input))
        {
            if(!is_valid_date(*d))
                fail(error_code::value_out_of_range,"invalid date value",position);
            return;
        }
        fail(error_code::type_mismatch,"value type does not match DATE column",position);
    }
    bool matches = (expected_type == data_type::INT && std::holds_alternative<std::int32_t>(input)) ||
                   (expected_type == data_type::FLOAT && std::holds_alternative<double>(input)) ||
                   (expected_type == data_type::VARCHAR && std::holds_alternative<std::string>(input));
    if(!matches)
        fail(error_code::type_mismatch,"value type does not match column",position);
    if(const std::string * text = std::get_if<std::string>(&input))
        if(text->size() > max_length)
            fail(error_code::value_out_of_range,"string exceeds column width",position);
}

void binding_visitor::validate_comparison(const bound_column& left,bound_operand& right,
    source_position position) const
{
    if(const bound_column * column = std::get_if<bound_column>(&right))
    {
        if(left.type != column->type)
            fail(error_code::type_mismatch,"incompatible comparison columns",position);
    }
    else if(value * literal_value = std::get_if<value>(&right))
        validate_value(*literal_value,left.type,std::numeric_limits<std::uint32_t>::max(),true,position);
    else
    {
        const bound_subquery& subquery = std::get<bound_subquery>(right);
        if(subquery.query->columns.size() != 1)
            fail(error_code::invalid_argument,"subquery must return one column",position);
        if(subquery.query->columns[0].type != left.type)
            fail(error_code::type_mismatch,"incompatible subquery type",position);
    }
}

bound_operand binding_visitor::bind_operand(const expression& node)
{
    node_result result = dispatch(node);
    if(bound_column * column = std::get_if<bound_column>(&result))
        return *column;
    if(value * literal_value = std::get_if<value>(&result))
        return std::move(*literal_value);
    if(bound_subquery * subquery = std::get_if<bound_subquery>(&result))
        return std::move(*subquery);
    fail(error_code::invalid_argument,"expected column, literal or subquery",node.position);
}

bound_filter binding_visitor::bind_conditions(const node_list<predicate>& conditions)
{
    bound_filter result;
    for(const node_ptr<predicate>& condition : conditions)
        result.push_back(bind_node<bound_predicate>(*condition));
    return result;
}

bound_comparison binding_visitor::bind_comparison(const comparison_predicate& node,
    comparison_operator operation)
{
    bound_column left = resolve_column(node.left);
    bound_operand right = bind_operand(*node.right);
    validate_comparison(left,right,node.position);
    return {left,operation,std::move(right)};
}

bound_subquery binding_visitor::bind_subquery(const select_statement& node)
{
    binding_visitor visitor(catalog_,scopes_);
    node.accept(visitor);
    bound_statement statement = visitor.take_result();
    bound_select query = std::move(std::get<bound_select>(statement));
    if(query.columns.size() != 1)
        fail(error_code::invalid_argument,"subquery must return one column",node.position);
    return {std::make_unique<bound_select>(std::move(query))};
}

bound_aggregate binding_visitor::bind_aggregate(const aggregate_expression& node,aggregate_function function)
{
    node_result argument = dispatch(*node.argument);
    bound_aggregate result;
    result.function = function;
    if(bound_column * column = std::get_if<bound_column>(&argument))
    {
        // This aggregate belongs to the current query's input rows.
        result.argument = *column;
        if((function == aggregate_function::sum || function == aggregate_function::average) &&
           column->type != data_type::INT && column->type != data_type::FLOAT)
            fail(error_code::type_mismatch,"SUM/AVG require a numeric column",node.position);
    }
    else if(function != aggregate_function::count || !std::holds_alternative<wildcard_result>(argument))
        fail(error_code::invalid_argument,"invalid aggregate argument",node.position);
    return result;
}

bound_selector binding_visitor::bind_selector(const expression& node)
{
    node_result result = dispatch(node);
    if(bound_column * column = std::get_if<bound_column>(&result))
        return *column;
    if(bound_aggregate * aggregate = std::get_if<bound_aggregate>(&result))
        return *aggregate;
    fail(error_code::invalid_argument,"invalid SELECT expression",node.position);
}

std::vector<bound_selector> binding_visitor::expand_wildcard() const
{
    std::vector<bound_selector> result;
    const query_scope& scope = scopes_.back();
    for(std::size_t source = 0;source < scope.tables.size();++source)
    {
        const table_schema& table = scope.tables[source].schema;
        for(std::size_t i = 0;i < table.columns.size();++i)
        {
            const column_schema& column = table.columns[i];
            result.emplace_back(bound_column{table.id,i,column.type,column_nullable(table,column),source,0});
        }
    }
    return result;
}

result_column binding_visitor::describe_selector(const bound_selector& selector) const
{
    if(const bound_column * column = std::get_if<bound_column>(&selector))
    {
        const table_schema& table = scopes_.at(scopes_.size() - column->scope_depth - 1).tables.at(column->source_index).schema;
        return {table.columns.at(column->ordinal).name,column->type,column->nullable};
    }
    const bound_aggregate& aggregate = std::get<bound_aggregate>(selector);
    result_column result;
    switch(aggregate.function)
    {
        case aggregate_function::count: result.label = "COUNT"; break;
        case aggregate_function::average: result.label = "AVG"; break;
        case aggregate_function::maximum: result.label = "MAX"; break;
        case aggregate_function::minimum: result.label = "MIN"; break;
        case aggregate_function::sum: result.label = "SUM"; break;
    }
    result.label += "(";
    if(aggregate.argument)
        result.label += describe_selector(bound_selector{*aggregate.argument}).label;
    else
        result.label += "*";
    result.label += ")";
    result.nullable = aggregate.function != aggregate_function::count;
    result.type = aggregate.function == aggregate_function::count ? data_type::INT :
                  aggregate.function == aggregate_function::average ? data_type::FLOAT : aggregate.argument->type;
    return result;
}

void binding_visitor::validate_grouping(const bound_select& query,source_position position) const
{
    bool grouped = query.group_by.has_value();
    for(const bound_selector& selector : query.projection)
        grouped = grouped || std::holds_alternative<bound_aggregate>(selector);
    if(!grouped)
        return;

    // Collect local columns proven constant per group via GROUP BY, WHERE equalities,
    // and functional dependencies from primary/non-null unique keys.
    auto make_key = [](std::size_t source_index,std::size_t ordinal) -> std::pair<std::size_t,std::size_t>
    {
        return {source_index,ordinal};
    };
    std::set<std::pair<std::size_t,std::size_t>> constant_cols;
    if(query.group_by && query.group_by->scope_depth == 0)
        constant_cols.insert(make_key(query.group_by->source_index,query.group_by->ordinal));

    bool changed = true;
    while(changed)
    {
        changed = false;
        for(const bound_predicate& pred : query.where)
        {
            const auto* cmp = std::get_if<bound_comparison>(&pred);
            if(!cmp || cmp->operation != comparison_operator::equal)
                continue;
            if(cmp->left.scope_depth != 0)
                continue;
            auto lkey = make_key(cmp->left.source_index,cmp->left.ordinal);
            if(const auto* rcol = std::get_if<bound_column>(&cmp->right))
            {
                if(rcol->scope_depth == 0)
                {
                    auto rkey = make_key(rcol->source_index,rcol->ordinal);
                    if(constant_cols.count(lkey) && constant_cols.insert(rkey).second)
                        changed = true;
                    if(constant_cols.count(rkey) && constant_cols.insert(lkey).second)
                        changed = true;
                }
                else if(constant_cols.insert(lkey).second)
                {
                    changed = true;
                }
            }
            else if(const auto* rval = std::get_if<value>(&cmp->right))
            {
                if(!std::holds_alternative<std::monostate>(*rval) && constant_cols.insert(lkey).second)
                    changed = true;
            }
        }

        for(std::size_t src = 0;src < query.tables.size();++src)
        {
            const table_schema& tbl = query.tables[src].schema;
            if(!tbl.primary_key)
                continue;
            bool pk_const = true;
            for(column_id cid : tbl.primary_key->columns)
            {
                auto it = std::find_if(tbl.columns.begin(),tbl.columns.end(),
                                       [&](const column_schema& c){return c.id == cid;});
                if(it == tbl.columns.end() || !constant_cols.count(make_key(src,it->ordinal)))
                {
                    pk_const = false;
                    break;
                }
            }
            if(pk_const)
            {
                for(const column_schema& col : tbl.columns)
                    if(constant_cols.insert(make_key(src,col.ordinal)).second)
                        changed = true;
            }
        }
    }

    std::vector<bound_column> columns;
    for(const bound_selector& selector : query.projection)
        if(const bound_column * column = std::get_if<bound_column>(&selector))
            columns.push_back(*column);
    if(query.order_by)
        columns.push_back(query.order_by->column);
    for(const bound_column& column : columns)
    {
        if(column.scope_depth > 0)
            continue;
        if(!constant_cols.count(make_key(column.source_index,column.ordinal)))
            fail(error_code::invalid_argument,"ungrouped column in aggregate query",position);
    }
}

std::uint64_t binding_visitor::parse_unsigned_count(const integer_literal& node) const
{
    std::uint64_t result = 0;
    if(node.text.empty())
        fail(error_code::value_out_of_range,"empty count",node.position);
    for(char digit : node.text)
    {
        if(digit < '0' || digit > '9' ||
           result > (std::numeric_limits<std::uint64_t>::max() - (digit - '0')) / 10)
            fail(error_code::value_out_of_range,"count out of range",node.position);
        result = result * 10 + static_cast<unsigned>(digit - '0');
    }
    return result;
}

void binding_visitor::visit(const create_database_statement& node)
{
    for(const database_info& database : catalog_.list_databases())
        if(database.name == node.name.text)
            fail(error_code::object_exists,"database already exists",node.name.position);
    result_.emplace<bound_statement>(bound_create_database{node.name.text});
}

void binding_visitor::visit(const show_tables_statement& node)
{
    require_database(node.position);
    result_.emplace<bound_statement>(bound_show_tables{});
}

void binding_visitor::visit(const show_indexes_statement& node)
{
    bound_show_indexes result;
    result.database = require_database(node.position);
    for(const table_info& table : catalog_.list_tables())
        result.tables.push_back({result.database,catalog_.describe_table(table.id)});
    result_.emplace<bound_statement>(std::move(result));
}

void binding_visitor::visit(const select_statement& node)
{
    require_database(node.position);
    bound_select query;
    for(const sql_name& name : node.tables)
        query.tables.push_back(resolve_table(name));
    if(query.tables.empty())
        fail(error_code::invalid_argument,"SELECT needs a source table",node.position);
    scopes_.push_back(query_scope{query.tables});
    query.where = bind_conditions(node.conditions);
    for(const node_ptr<expression>& selector : node.selectors)
    {
        if(dynamic_cast<const wildcard_expression*>(selector.get()))
        {
            std::vector<bound_selector> expanded = expand_wildcard();
            for(const bound_selector& s : expanded)
                query.columns.push_back(describe_selector(s));
            query.projection.insert(query.projection.end(),expanded.begin(),expanded.end());
        }
        else
        {
            bound_selector bound = bind_selector(*selector);
            result_column desc = describe_selector(bound);
            if(const auto* agg = dynamic_cast<const aggregate_expression*>(selector.get()))
            {
                if(const auto* col = dynamic_cast<const column_expression*>(agg->argument.get()))
                {
                    if(col->column.table.has_value())
                    {
                        const std::size_t lparen = desc.label.find('(');
                        if(lparen != std::string::npos)
                            desc.label = desc.label.substr(0,lparen + 1) +
                                col->column.table->text + "." + col->column.column.text + ")";
                    }
                }
            }
            query.columns.push_back(std::move(desc));
            query.projection.push_back(std::move(bound));
        }
    }
    if(node.group_by)
        query.group_by = resolve_column(*node.group_by);
    if(node.order_by)
        query.order_by = bind_node<bound_order>(*node.order_by);
    if(node.limit)
        query.limit = bind_node<bound_limit>(*node.limit);
    validate_grouping(query,node.position);
    scopes_.pop_back();
    result_.emplace<bound_statement>(std::move(query));
}

void binding_visitor::visit(const insert_statement& node)
{
    bound_insert result;
    result.table = resolve_table(node.table);
    for(const node_list<literal>& inputs : node.rows)
    {
        if(inputs.size() != result.table.schema.columns.size())
            fail(error_code::invalid_argument,"INSERT must supply every column",node.position);
        row values;
        for(std::size_t i = 0;i < inputs.size();++i)
        {
            const column_schema& column = result.table.schema.columns[i];
            value input = bind_node<value>(*inputs[i]);
            validate_value(input,column.type,column.max_length,
                           column_nullable(result.table.schema,column),inputs[i]->position);
            values.push_back(std::move(input));
        }
        result.rows.push_back(std::move(values));
    }
    result_.emplace<bound_statement>(std::move(result));
}

void binding_visitor::visit(const update_statement& node)
{
    bound_update result;
    result.table = resolve_table(node.table);
    scopes_.push_back(query_scope{{result.table}});
    std::vector<std::size_t> ordinals;
    for(const assignment& item : node.assignments)
    {
        std::size_t ordinal = resolve_table_column(result.table.schema,item.column);
        if(std::find(ordinals.begin(),ordinals.end(),ordinal) != ordinals.end())
            fail(error_code::invalid_argument,"duplicate SET column",item.column.position);
        ordinals.push_back(ordinal);
    }
    // Bind every WHERE before converting assignment values.
    result.where = bind_conditions(node.conditions);
    for(std::size_t i = 0;i < node.assignments.size();++i)
    {
        const assignment& item = node.assignments[i];
        const column_schema& column = result.table.schema.columns[ordinals[i]];
        value replacement = bind_node<value>(*item.replacement);
        bool nullable = column_nullable(result.table.schema,column);
        validate_value(replacement,column.type,column.max_length,nullable,item.replacement->position);
        result.assignments.push_back({{result.table.schema.id,ordinals[i],column.type,nullable,0,0},std::move(replacement)});
    }
    scopes_.pop_back();
    result_.emplace<bound_statement>(std::move(result));
}

void binding_visitor::visit(const delete_statement& node)
{
    bound_delete result;
    result.table = resolve_table(node.table);
    scopes_.push_back(query_scope{{result.table}});
    result.where = bind_conditions(node.conditions);
    scopes_.pop_back();
    result_.emplace<bound_statement>(std::move(result));
}

void binding_visitor::visit(const load_statement& node)
{
    bound_load result;
    result.table = resolve_table(node.table);
    std::string path = std::get<std::string>(bind_node<value>(node.path));
    result.delimiter = std::get<std::string>(bind_node<value>(node.delimiter));
    if(path.empty() || path.find('\0') != std::string::npos)
        fail(error_code::invalid_argument,"invalid input path",node.path.position);
    if(result.delimiter.empty())
        fail(error_code::invalid_argument,"empty input delimiter",node.delimiter.position);
    result.input_path = path;
    result_.emplace<bound_statement>(std::move(result));
}

void binding_visitor::visit(const value_list_expression& node)
{
    std::vector<value> values;
    for(const node_ptr<literal>& input : node.values)
        values.push_back(bind_node<value>(*input));
    result_.emplace<std::vector<value>>(std::move(values));
}

void binding_visitor::visit(const in_predicate& node)
{
    bound_in result;
    result.column = resolve_column(node.left);
    node_result right = dispatch(*node.right);
    if(std::vector<value> * values = std::get_if<std::vector<value>>(&right))
    {
        for(value& input : *values)
        {
            bound_operand operand{std::move(input)};
            validate_comparison(result.column,operand,node.position);
            input = std::move(std::get<value>(operand));
        }
        result.right = std::move(*values);
    }
    else if(bound_subquery * query = std::get_if<bound_subquery>(&right))
    {
        bound_operand operand = std::move(*query);
        validate_comparison(result.column,operand,node.position);
        result.right = std::move(std::get<bound_subquery>(operand));
    }
    else
        fail(error_code::invalid_argument,"IN needs a value list or subquery",node.position);
    result_.emplace<bound_predicate>(std::move(result));
}

void binding_visitor::visit(const like_predicate& node)
{
    bound_column column = resolve_column(node.left);
    if(column.type != data_type::VARCHAR)
        fail(error_code::type_mismatch,"LIKE needs a string column",node.position);
    std::string pattern = std::get<std::string>(bind_node<value>(node.pattern));
    result_.emplace<bound_predicate>(bound_like{column,std::move(pattern)});
}

void binding_visitor::visit(const limit_clause& node)
{
    bound_limit result;
    result.count = parse_unsigned_count(node.count);
    if(node.offset)
        result.offset = parse_unsigned_count(*node.offset);
    result_.emplace<bound_limit>(result);
}

void binding_visitor::visit(const varchar_type& node)
{
    std::uint64_t width = parse_unsigned_count(node.max_length);
    if(width == 0 || width > 65535)
        fail(error_code::value_out_of_range,"VARCHAR width must be within 1..65535",node.max_length.position);
    result_.emplace<bound_type>(bound_type{data_type::VARCHAR,static_cast<std::uint32_t>(width)});
}

void binding_visitor::visit(const column_declaration& node)
{
    column_definition column;
    column.name = node.name.text;
    bound_type type = bind_node<bound_type>(*node.type);
    column.type = type.type;
    column.max_length = type.max_length;
    if(node.not_null)
    {
        bind_node<not_null_result>(*node.not_null);
        column.nullable = false;
    }
    if(node.default_value)
    {
        column.has_default = true;
        column.default_value = bind_node<value>(*node.default_value);
        validate_value(column.default_value,column.type,column.max_length,column.nullable,node.default_value->position);
    }
    result_.emplace<column_definition>(std::move(column));
}

void binding_visitor::visit(const drop_database_statement& node)
{
    result_.emplace<bound_statement>(bound_drop_database{resolve_database(node.name)});
}

void binding_visitor::visit(const use_database_statement& node)
{
    result_.emplace<bound_statement>(bound_use_database{resolve_database(node.name)});
}

void binding_visitor::visit(const show_databases_statement&)
{
    result_.emplace<bound_statement>(bound_show_databases{});
}

void binding_visitor::visit(const noop_statement&)
{
    result_.emplace<bound_statement>(bound_noop{});
}

void binding_visitor::visit(const describe_table_statement& node)
{
    result_.emplace<bound_statement>(bound_describe_table{resolve_table(node.table)});
}

void binding_visitor::visit(const integer_literal& node)
{
    result_.emplace<value>(binder{}.bind_literal(node));
}

void binding_visitor::visit(const floating_literal& node)
{
    result_.emplace<value>(binder{}.bind_literal(node));
}

void binding_visitor::visit(const string_literal& node)
{
    result_.emplace<value>(binder{}.bind_literal(node));
}

void binding_visitor::visit(const null_literal& node)
{
    result_.emplace<value>(binder{}.bind_literal(node));
}

void binding_visitor::visit(const column_expression& node)
{
    result_.emplace<bound_column>(resolve_column(node.column));
}

void binding_visitor::visit(const wildcard_expression&)
{
    result_.emplace<wildcard_result>(wildcard_result{});
}

void binding_visitor::visit(const subquery_expression& node)
{
    result_.emplace<bound_subquery>(bind_subquery(*node.query));
}

void binding_visitor::visit(const integer_type&)
{
    result_.emplace<bound_type>(bound_type{data_type::INT,0});
}

void binding_visitor::visit(const floating_type&)
{
    result_.emplace<bound_type>(bound_type{data_type::FLOAT,0});
}

void binding_visitor::visit(const date_type&)
{
    result_.emplace<bound_type>(bound_type{data_type::DATE,0});
}

void binding_visitor::visit(const not_null_attribute&)
{
    result_.emplace<not_null_result>(not_null_result{});
}

void binding_visitor::visit(const default_attribute& node)
{
    result_.emplace<value>(bind_node<value>(*node.value));
}

void binding_visitor::visit(const count_expression& node)
{
    result_.emplace<bound_aggregate>(bind_aggregate(node,aggregate_function::count));
}

void binding_visitor::visit(const average_expression& node)
{
    result_.emplace<bound_aggregate>(bind_aggregate(node,aggregate_function::average));
}

void binding_visitor::visit(const maximum_expression& node)
{
    result_.emplace<bound_aggregate>(bind_aggregate(node,aggregate_function::maximum));
}

void binding_visitor::visit(const minimum_expression& node)
{
    result_.emplace<bound_aggregate>(bind_aggregate(node,aggregate_function::minimum));
}

void binding_visitor::visit(const sum_expression& node)
{
    result_.emplace<bound_aggregate>(bind_aggregate(node,aggregate_function::sum));
}

void binding_visitor::visit(const equal_predicate& node)
{
    result_.emplace<bound_predicate>(bind_comparison(node,comparison_operator::equal));
}

void binding_visitor::visit(const not_equal_predicate& node)
{
    result_.emplace<bound_predicate>(bind_comparison(node,comparison_operator::not_equal));
}

void binding_visitor::visit(const less_predicate& node)
{
    result_.emplace<bound_predicate>(bind_comparison(node,comparison_operator::less));
}

void binding_visitor::visit(const less_equal_predicate& node)
{
    result_.emplace<bound_predicate>(bind_comparison(node,comparison_operator::less_equal));
}

void binding_visitor::visit(const greater_predicate& node)
{
    result_.emplace<bound_predicate>(bind_comparison(node,comparison_operator::greater));
}

void binding_visitor::visit(const greater_equal_predicate& node)
{
    result_.emplace<bound_predicate>(bind_comparison(node,comparison_operator::greater_equal));
}

void binding_visitor::visit(const is_null_predicate& node)
{
    result_.emplace<bound_predicate>(bound_null_check{resolve_column(node.left),false});
}

void binding_visitor::visit(const is_not_null_predicate& node)
{
    result_.emplace<bound_predicate>(bound_null_check{resolve_column(node.left),true});
}

void binding_visitor::visit(const ascending_order& node)
{
    result_.emplace<bound_order>(bound_order{resolve_column(node.column),sort_direction::ascending});
}

void binding_visitor::visit(const descending_order& node)
{
    result_.emplace<bound_order>(bound_order{resolve_column(node.column),sort_direction::descending});
}

void binding_visitor::validate_key_name(const std::optional<sql_name>& name,bool index) const
{
    if(!name)
        return;
    const table_schema& table = definition_table_->schema;
    if(index)
    {
        for(const index_schema& item : table.indexes)
            if(item.name == name->text)
                fail(error_code::object_exists,"index already exists: " + name->text,name->position);
    }
    else
    {
        if(table.primary_key && table.primary_key->name == name->text)
            fail(error_code::object_exists,"constraint already exists: " + name->text,name->position);
        for(const foreign_key_schema& item : table.foreign_keys)
            if(item.name == name->text)
                fail(error_code::object_exists,"constraint already exists: " + name->text,name->position);
    }
}

void binding_visitor::visit(const index_declaration& node)
{
    validate_key_name(node.name,true);
    bound_index_definition result;
    if(node.name)
        result.name = node.name->text;
    result.columns = resolve_key_columns(definition_table_->schema,node.columns);
    result_.emplace<bound_index_definition>(std::move(result));
}

void binding_visitor::visit(const unique_declaration& node)
{
    validate_key_name(node.name,true);
    unique_result result;
    if(node.name)
        result.definition.name = node.name->text;
    result.definition.columns = resolve_key_columns(definition_table_->schema,node.columns);
    result_.emplace<unique_result>(std::move(result));
}

void binding_visitor::visit(const primary_key_declaration& node)
{
    if(definition_table_->schema.primary_key)
        fail(error_code::primary_key_definition,"table already has a primary key",node.position);
    validate_key_name(node.name,false);
    bound_primary_key_definition result;
    if(node.name)
        result.name = node.name->text;
    result.columns = resolve_key_columns(definition_table_->schema,node.columns);
    result_.emplace<bound_primary_key_definition>(std::move(result));
}

void binding_visitor::validate_foreign_key(const bound_foreign_key_definition& definition,
    source_position position) const
{
    const table_schema& child = definition_table_->schema;
    const table_schema& parent = definition.references_self ? child : definition.parent_table->schema;
    if(definition.child_columns.size() != definition.parent_columns.size())
        fail(error_code::foreign_key_violation,"foreign key column counts differ",position);
    std::vector<column_id> parent_ids;
    for(std::size_t i = 0;i < definition.child_columns.size();++i)
    {
        const column_schema& left = child.columns[definition.child_columns[i]];
        const column_schema& right = parent.columns[definition.parent_columns[i]];
        if(left.type != right.type || left.max_length != right.max_length)
            fail(error_code::foreign_key_violation,"foreign key column types differ",position);
        parent_ids.push_back(right.id);
    }
    // Match the catalog's current FK contract: reference the full primary key.
    if(!parent.primary_key || parent.primary_key->columns != parent_ids)
        fail(error_code::foreign_key_violation,"foreign key must reference the parent primary key",position);
}

void binding_visitor::visit(const foreign_key_declaration& node)
{
    validate_key_name(node.name,false);
    bound_foreign_key_definition result;
    if(node.name)
        result.name = node.name->text;
    result.child_columns = resolve_key_columns(definition_table_->schema,node.columns);
    result.references_self = node.parent_table.text == definition_table_->schema.name;
    if(!result.references_self)
        result.parent_table = resolve_table(node.parent_table);
    const table_schema& parent = result.references_self ? definition_table_->schema : result.parent_table->schema;
    result.parent_columns = resolve_key_columns(parent,node.parent_columns);
    validate_foreign_key(result,node.position);
    result_.emplace<bound_foreign_key_definition>(std::move(result));
}

void binding_visitor::visit(const create_table_statement& node)
{
    bound_create_table result;
    result.database = require_database(node.position);
    result.request.name = node.table.text;
    for(const table_info& table : catalog_.list_tables())
        if(table.name == node.table.text)
            fail(error_code::object_exists,"table already exists",node.table.position);

    for(const node_ptr<field_declaration>& field : node.fields)
    {
        if(const column_declaration * column = dynamic_cast<const column_declaration*>(field.get()))
        {
            for(const column_definition& previous : result.request.columns)
                if(previous.name == column->name.text)
                    fail(error_code::invalid_argument,"duplicate column name",column->name.position);
            result.request.columns.push_back(bind_node<column_definition>(*column));
        }
    }
    // Reuse catalog definition validation on a private snapshot. These provisional
    // IDs are used only to validate schema/constraints; no allocator is published.
    database_catalog scratch;
    scratch.id = result.database;
    definition_table_ = bound_table{result.database,from_definition(result.request,scratch)};
    for(const node_ptr<field_declaration>& field : node.fields)
    {
        if(const primary_key_declaration * key = dynamic_cast<const primary_key_declaration*>(field.get()))
        {
            if(result.primary_key)
                fail(error_code::primary_key_definition,"multiple primary keys",key->position);
            result.primary_key = bind_node<bound_primary_key_definition>(*key);
            primary_key_definition definition;
            definition.name = result.primary_key->name;
            for(const sql_name& column : key->columns)
                definition.columns.push_back(column.text);
            result.request.primary_key = std::move(definition);
        }
    }
    scratch.next_object_id = 1;
    definition_table_->schema = from_definition(result.request,scratch);
    // Anonymous constraint names belong to the real catalog allocator at execution.
    // Do not mistake a provisional generated name for an explicit SQL name.
    if(result.primary_key && !result.primary_key->name)
        definition_table_->schema.primary_key->name.clear();
    for(const node_ptr<field_declaration>& field : node.fields)
    {
        if(const foreign_key_declaration * key = dynamic_cast<const foreign_key_declaration*>(field.get()))
        {
            bound_foreign_key_definition bound = bind_node<bound_foreign_key_definition>(*key);
            for(const bound_foreign_key_definition& previous : result.foreign_keys)
                if(bound.name && previous.name == bound.name)
                    fail(error_code::object_exists,"duplicate constraint name",key->position);
            foreign_key_definition definition;
            definition.name = bound.name;
            definition.parent_table = key->parent_table.text;
            for(const sql_name& column : key->columns)
                definition.child_columns.push_back(column.text);
            for(const sql_name& column : key->parent_columns)
                definition.parent_columns.push_back(column.text);
            result.request.foreign_keys.push_back(std::move(definition));
            result.foreign_keys.push_back(std::move(bound));
        }
    }
    definition_table_.reset();
    result_.emplace<bound_statement>(std::move(result));
}

void binding_visitor::visit(const add_key_statement& node)
{
    bound_table table = resolve_table(node.table);
    definition_table_ = table;
    node_result key = dispatch(*node.key);
    if(bound_index_definition * definition = std::get_if<bound_index_definition>(&key))
        result_.emplace<bound_statement>(bound_add_index{table,std::move(*definition)});
    else if(bound_primary_key_definition * definition = std::get_if<bound_primary_key_definition>(&key))
        result_.emplace<bound_statement>(bound_add_primary_key{table,std::move(*definition)});
    else if(bound_foreign_key_definition * definition = std::get_if<bound_foreign_key_definition>(&key))
        result_.emplace<bound_statement>(bound_add_foreign_key{table,std::move(*definition)});
    else if(unique_result * definition = std::get_if<unique_result>(&key))
        result_.emplace<bound_statement>(bound_add_unique{table,std::move(definition->definition)});
    else
        fail(error_code::internal_error,"invalid key binding result",node.position);
    definition_table_.reset();
}

void binding_visitor::visit(const drop_index_statement& node)
{
    bound_table table = resolve_table(node.table);
    for(const index_schema& index : table.schema.indexes)
    {
        if(index.name != node.name.text)
            continue;
        if(index.origin != index_origin::explicit_index && index.origin != index_origin::unique)
            fail(error_code::dependency_exists,"index is owned by a constraint",node.name.position);
        result_.emplace<bound_statement>(bound_drop_index{table,index.id});
        return;
    }
    fail(error_code::object_not_found,"index does not exist",node.name.position);
}

void binding_visitor::visit(const drop_primary_key_statement& node)
{
    bound_table table = resolve_table(node.table);
    if(!table.schema.primary_key || (node.name && node.name->text != table.schema.primary_key->name))
        fail(error_code::primary_key_definition,"primary key does not exist",node.position);
    for(const table_info& other : catalog_.list_tables())
        for(const foreign_key_schema& key : catalog_.describe_table(other.id).foreign_keys)
            if(key.parent_table == table.schema.id)
                fail(error_code::dependency_exists,"primary key is referenced by a foreign key",node.position);
    result_.emplace<bound_statement>(bound_drop_primary_key{table,table.schema.primary_key->id});
}

void binding_visitor::visit(const drop_foreign_key_statement& node)
{
    bound_table table = resolve_table(node.table);
    for(const foreign_key_schema& key : table.schema.foreign_keys)
        if(key.name == node.name.text)
        {
            result_.emplace<bound_statement>(bound_drop_foreign_key{table,key.id});
            return;
        }
    fail(error_code::object_not_found,"foreign key does not exist",node.name.position);
}

void binding_visitor::visit(const drop_table_statement& node)
{
    bound_table table = resolve_table(node.table);
    for(const table_info& other : catalog_.list_tables())
    {
        if(other.id == table.schema.id)
            continue;
        for(const foreign_key_schema& key : catalog_.describe_table(other.id).foreign_keys)
            if(key.parent_table == table.schema.id)
                fail(error_code::dependency_exists,"table is referenced by a foreign key",node.position);
    }
    result_.emplace<bound_statement>(bound_drop_table{table});
}

} // namespace

/*
    CLASS : BINDER
    docs:
        Borrow the current polymorphic AST and database_manager only during bind.
        database_manager owns the current database; do not duplicate session state.
        Produce owned stable IDs, schema snapshots, column ordinals and typed values.
        Do not open heap files, obtain leases, change metadata or print diagnostics.
        Literal and statement binding are implemented below.

    methods:
        bind_literal : Convert INT spelling to int32, FLOAT to finite double, and
                       remove the grammar's outer quotes from strings. Preserve NULL.
                       Fully consume numbers; reject overflow and implicit coercions.
        bind         : Visit all grammar nodes, checking current database,
                       objects, columns, types/ranges/widths and non-null requirements.
                       Validate all static INSERT rows before any row can be written.
                       Bind every predicate before allowing evaluation to short-circuit.

    errors:
        Use source positions in error_context; never parse exception message text.
        Unsupported feature -> feature_unsupported; missing object -> object_not_found;
        invalid SET duplicates -> invalid_argument; value conversion -> value_out_of_range.
        No partially bound statement or changed catalog is published on failure.
*/

value binder::bind_literal(const literal& input) const
{
    error_context context;
    context.operation = "bind_literal";
    context.line = input.position.line;
    context.column = input.position.column;

    if(dynamic_cast<const null_literal*>(&input))
        return std::monostate{};

    if(const string_literal* p = dynamic_cast<const string_literal*>(&input))
    {
        // The parser retains the outer quotes; this grammar has no escape syntax.
        if(p->text.size() < 2 || p->text.front() != '\'' || p->text.back() != '\'')
            throw db_error(
                error_code::internal_error,
                "invalid string literal AST",
                context
            );
        return p->text.substr(1, p->text.size() - 2);
    }

    try
    {
        if(const integer_literal* p = dynamic_cast<const integer_literal*>(&input))
        {
            std::size_t consumed = 0;
            const long long result = std::stoll(p->text, &consumed);

            if(consumed != p->text.size())
                throw db_error(
                    error_code::value_out_of_range,
                    "invalid integer literal",
                    context
                );

            if(result < std::numeric_limits<std::int32_t>::min() || result > std::numeric_limits<std::int32_t>::max())
                throw db_error(
                    error_code::value_out_of_range,
                    "integer out of range of INT",
                    context
                );


            return static_cast<std::int32_t>(result);
        }
        else if(const floating_literal* p = dynamic_cast<const floating_literal*>(&input))
        {
            std::size_t consumed = 0;
            const double result = std::stod(p->text, &consumed);

            if(consumed != p->text.size() || !std::isfinite(result))
                throw db_error(
                    error_code::value_out_of_range,
                    "invalid or non-finite FLOAT",
                    context
                );
            return result;
        }
    }
    catch(const std::invalid_argument&)
    {
        throw db_error(
            error_code::value_out_of_range,
            "invalid numeric literal",
            context
        );
    }
    catch(const std::out_of_range&)
    {
        throw db_error(
            error_code::value_out_of_range,
            "numeric literal out of range",
            context
        );
    }

    throw db_error(
        error_code::internal_error,
        "unknown literal type",
        context
    );
}


bound_statement binder::bind(const statement& ast,const database_manager& catalog) const
{
    try
    {
        binding_visitor visitor(catalog);
        ast.accept(visitor);
        return visitor.take_result();
    }
    catch(const db_error& error)
    {
        error_context context = error.context();
        if(!context.line)
        {
            context.line = ast.position.line;
            context.column = ast.position.column;
        }
        if(context.operation.empty())
            context.operation = "bind";
        throw db_error(error.code(),error.what(),context);
    }
}


/*
    CLASS : SEQ SCAN / FILTER / PROJECTION EXECUTORS
    docs:
        schema is fixed before reading any row, including empty queries.
        SeqScan borrows the manager, owns a lease/scan while open, and decodes records.
        Filter/Projection own their children, predicates and projection information.
        WHERE keeps only true; ordinary comparisons with NULL yield unknown.
        next returns an independent row with no page guard held after return.
        DML target collection keeps scan_item.id separately from this row-only API.

    states:
        Implement created -> opened -> exhausted and idempotent close.
        open is allowed once; exhausted next stays nullopt; closed next is an error.
        On failure close and discard the pipeline; never translate an error to EOF.

    methods:
        constructors : Own binding/projection data, validate non-null children and
                       compute the fixed schema without scanning or opening tables.
        schema       : Return a borrowed const reference valid until destruction;
                       no allocation, I/O or exceptions.
        open         : SeqScan acquires its lease/scan; wrappers open their child.
        next         : Scan/decode, filter, or project one independently owned row.
        close        : Release scans before leases; close children; never flush storage.
        destructors  : Best-effort non-throwing resource release only.

    implementation:
        executor owns the common lifecycle. Derived do_* methods implement
        scanning, predicate evaluation and projection; destructors call close().
*/


seq_scan_executor::seq_scan_executor(
    database_manager& catalog,
    bound_table table
):  catalog_(catalog),
    table_(std::move(table))
{
    columns_.reserve(table_.schema.columns.size());
    for(const column_schema& column : table_.schema.columns)
    {
        columns_.push_back({
            column.name,
            column.type,
            column_nullable(table_.schema, column)
        });
    }
}


seq_scan_executor::~seq_scan_executor()noexcept
{
    close();
}


const result_schema& seq_scan_executor::schema() const noexcept
{
    return columns_;
}


void executor::open()
{
    if(state_ != executor_state::created)
        throw db_error(
            error_code::internal_error,
            "executor can only be opened once"
        );

    try
    {
        do_open();
        state_ = executor_state::opened;
    }
    catch(...)
    {
        close();
        throw;
    }
}

std::optional<row> executor::next()
{
    if(state_ == executor_state::exhausted)
        return std::nullopt;
    if(state_ != executor_state::opened)
        throw db_error(
            error_code::internal_error,
            "executor is not open"
        );

    try
    {
        std::optional<row> result = do_next();
        if(!result)
            state_ = executor_state::exhausted;
        return result;
    }
    catch(...)
    {
        close();
        throw;
    }
}

void executor::close() noexcept
{
    if(state_ == executor_state::closed)
        return;
    state_ = executor_state::closed;
    do_close();
}

void seq_scan_executor::do_open()
{
    std::optional<database_id> current = catalog_.current_database();
    if(!current || table_.database != *current)
        throw db_error(
            error_code::no_database,
            "scan executor requires its bound database to be selected"
        );

    lease_.emplace(catalog_.open_table(table_.schema.id));
    scan_.emplace(lease_->records().scan());
}

void seq_scan_executor::do_close() noexcept
{
    scan_.reset();
    lease_.reset();
}

std::optional<row> seq_scan_executor::do_next()
{
    rid id_val;
    const std::byte* raw = nullptr;
    if(!scan_->next_raw(id_val,raw))
        return std::nullopt;
    const row_codec & codec_ = lease_->codec();
    return codec_.decode_raw(raw,codec_.record_size());
}

namespace
{

void check_value_type(const value& input,data_type type)
{
    if(std::holds_alternative<std::monostate>(input))
        return;
    bool matches = (type == data_type::INT && std::holds_alternative<std::int32_t>(input)) ||
                   (type == data_type::FLOAT && std::holds_alternative<double>(input)) ||
                   (type == data_type::VARCHAR && std::holds_alternative<std::string>(input)) ||
                   (type == data_type::DATE && std::holds_alternative<date_value>(input));
    if(!matches)
        throw db_error(error_code::type_mismatch,"predicate value has the wrong type");
    if(const date_value * d = std::get_if<date_value>(&input))
        if(!is_valid_date(*d))
            throw db_error(error_code::value_out_of_range,"invalid date predicate value");
    if(const double * number = std::get_if<double>(&input))
        if(!std::isfinite(*number))
            throw db_error(error_code::value_out_of_range,"non-finite predicate value");
}

void check_comparison_operator(comparison_operator operation)
{
    switch(operation)
    {
        case comparison_operator::equal:
        case comparison_operator::not_equal:
        case comparison_operator::less:
        case comparison_operator::less_equal:
        case comparison_operator::greater:
        case comparison_operator::greater_equal:
            return;
    }
    throw db_error(error_code::invalid_argument,"invalid comparison operator");
}

truth_value compare_values(const value& left,const value& right,comparison_operator operation)
{
    if(std::holds_alternative<std::monostate>(left) || std::holds_alternative<std::monostate>(right))
        return truth_value::unknown;
    if(left.index() != right.index())
        throw db_error(error_code::type_mismatch,"incompatible predicate values");
    // Alternatives match, so variant ordering compares the contained values.
    bool result = false;
    switch(operation)
    {
        case comparison_operator::equal: result = left == right; break;
        case comparison_operator::not_equal: result = left != right; break;
        case comparison_operator::less: result = left < right; break;
        case comparison_operator::less_equal: result = left <= right; break;
        case comparison_operator::greater: result = left > right; break;
        case comparison_operator::greater_equal: result = left >= right; break;
    }
    return result ? truth_value::true_value : truth_value::false_value;
}

// VARCHAR stores bytes. LIKE '_' consumes one valid UTF-8 code point;
// invalid UTF-8 bytes remain individually matchable. Literals compare exactly.
std::size_t next_character(const std::string& text,std::size_t position)
{
    unsigned char first = static_cast<unsigned char>(text[position]);
    std::size_t length = first >= 0xc2 && first <= 0xdf ? 2 :
                         first >= 0xe0 && first <= 0xef ? 3 :
                         first >= 0xf0 && first <= 0xf4 ? 4 : 1;
    if(length > text.size() - position)
        return position + 1;
    for(std::size_t i = 1;i < length;++i)
    {
        unsigned char byte = static_cast<unsigned char>(text[position + i]);
        if(byte < 0x80 || byte > 0xbf)
            return position + 1;
    }
    if(length >= 3)
    {
        unsigned char second = static_cast<unsigned char>(text[position + 1]);
        if((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
           (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
            return position + 1;
    }
    return position + length;
}

bool like_matches(const std::string& text,const std::string& pattern)
{
    std::size_t input = 0;
    std::size_t token = 0;
    std::size_t star = std::string::npos;
    std::size_t retry = 0;
    while(input < text.size())
    {
        if(token < pattern.size() && pattern[token] == '%')
        {
            star = token++;
            retry = input;
        }
        else if(token < pattern.size() && pattern[token] == '_')
        {
            input = next_character(text,input);
            ++token;
        }
        else if(token < pattern.size() && pattern[token] == text[input])
        {
            ++token;
            ++input;
        }
        else if(star != std::string::npos && retry < text.size())
        {
            retry = next_character(text,retry);
            input = retry;
            token = star + 1;
        }
        else
            return false;
    }
    while(token < pattern.size() && pattern[token] == '%')
        ++token;
    return token == pattern.size();
}

// Explicit close while dynamic dispatch is still available, including on error.
class subquery_guard
{
public:
    std::unique_ptr<executor> pipeline;

    explicit subquery_guard(std::unique_ptr<executor> input):pipeline(std::move(input))
    {
        if(!pipeline)
            throw db_error(error_code::internal_error,"subquery factory returned a null executor");
    }

    ~subquery_guard() noexcept
    {
        pipeline->close();
    }

    subquery_guard(const subquery_guard&) = delete;
    subquery_guard& operator=(const subquery_guard&) = delete;
};

void check_subquery_schema(const executor& pipeline,data_type type)
{
    if(pipeline.schema().size() != 1 || pipeline.schema()[0].type != type)
        throw db_error(error_code::internal_error,"subquery executor schema does not match binding");
}

const value& single_value(const row& input,data_type type)
{
    if(input.size() != 1)
        throw db_error(error_code::internal_error,"subquery returned a non-scalar row");
    check_value_type(input[0],type);
    return input[0];
}

} // namespace

filter_executor::filter_executor(std::unique_ptr<executor> child,bound_filter predicates,
    filter_context context)
    : child_(std::move(child)),
      predicates_(std::move(predicates)),
      context_(std::move(context))
{
    if(!child_)
        throw db_error(error_code::invalid_argument,"filter requires a child executor");
    columns_ = child_->schema();
    for(const bound_predicate& predicate : predicates_)
    {
        if(const bound_comparison * comparison = std::get_if<bound_comparison>(&predicate))
        {
            validate_column(comparison->left);
            check_comparison_operator(comparison->operation);
            if(const bound_column * column = std::get_if<bound_column>(&comparison->right))
            {
                validate_column(*column);
                if(column->type != comparison->left.type)
                    throw db_error(error_code::type_mismatch,"incompatible comparison columns");
            }
            else if(const value * literal_value = std::get_if<value>(&comparison->right))
                check_value_type(*literal_value,comparison->left.type);
            else
                validate_subquery(std::get<bound_subquery>(comparison->right),comparison->left.type);
        }
        else if(const bound_null_check * check = std::get_if<bound_null_check>(&predicate))
            validate_column(check->column);
        else if(const bound_in * in = std::get_if<bound_in>(&predicate))
        {
            validate_column(in->column);
            if(const std::vector<value> * values = std::get_if<std::vector<value>>(&in->right))
            {
                for(const value& input : *values)
                    check_value_type(input,in->column.type);
            }
            else
                validate_subquery(std::get<bound_subquery>(in->right),in->column.type);
        }
        else
        {
            const bound_like& like = std::get<bound_like>(predicate);
            validate_column(like.column);
            if(like.column.type != data_type::VARCHAR)
                throw db_error(error_code::type_mismatch,"LIKE requires a string column");
        }
    }
}

filter_executor::~filter_executor() noexcept
{
    close();
}

const result_schema& filter_executor::schema() const noexcept
{
    return columns_;
}

void filter_executor::validate_column(const bound_column& column) const
{
    if(context_.resolve_column)
        return; // Mapping validation belongs to the supplied planner/resolver.
    if(column.source_index != 0 || column.scope_depth != 0)
        throw db_error(error_code::invalid_argument,"nonlocal columns require a filter resolver");
    if(column.ordinal >= columns_.size())
        throw db_error(error_code::invalid_argument,"filter column is outside its input schema");
    if(column.type != columns_[column.ordinal].type)
        throw db_error(error_code::type_mismatch,"filter column type does not match its input");
}

void filter_executor::validate_subquery(const bound_subquery& query,data_type type) const
{
    if(!query.query || query.query->columns.size() != 1)
        throw db_error(error_code::invalid_argument,"filter subquery must have one output column");
    if(query.query->columns[0].type != type)
        throw db_error(error_code::type_mismatch,"filter subquery has an incompatible type");
    if(!context_.make_subquery)
        throw db_error(error_code::invalid_argument,"filter subquery requires an executor factory");
}

value filter_executor::read_column(const bound_column& column,const row& input) const
{
    if(context_.resolve_column)
    {
        value result = context_.resolve_column(column,input);
        check_value_type(result,column.type);
        return result;
    }
    if(column.ordinal >= input.size())
        throw db_error(error_code::internal_error,"filter input is missing a column");
    check_value_type(input[column.ordinal],column.type);
    return input[column.ordinal];
}

value filter_executor::read_operand(const bound_operand& operand,const row& input) const
{
    if(const bound_column * column = std::get_if<bound_column>(&operand))
        return read_column(*column,input);
    if(const value * literal_value = std::get_if<value>(&operand))
        return *literal_value;
    const bound_select& query = *std::get<bound_subquery>(operand).query;
    subquery_guard child(context_.make_subquery(query,input));
    data_type type = query.columns[0].type;
    check_subquery_schema(*child.pipeline,type);
    child.pipeline->open();
    std::optional<row> first = child.pipeline->next();
    if(!first)
        return std::monostate{};
    value result = single_value(*first,type);
    if(child.pipeline->next())
        throw db_error(error_code::invalid_argument,"scalar subquery returned more than one row");
    return result;
}

truth_value filter_executor::evaluate(const bound_predicate& predicate,const row& input) const
{
    if(const bound_comparison * comparison = std::get_if<bound_comparison>(&predicate))
    {
        value left = read_column(comparison->left,input);
        value right = read_operand(comparison->right,input);
        return compare_values(left,right,comparison->operation);
    }
    if(const bound_null_check * check = std::get_if<bound_null_check>(&predicate))
    {
        bool is_null = std::holds_alternative<std::monostate>(read_column(check->column,input));
        return is_null != check->negated ? truth_value::true_value : truth_value::false_value;
    }
    if(const bound_in * in = std::get_if<bound_in>(&predicate))
    {
        value left = read_column(in->column,input);
        truth_value result = truth_value::false_value;
        if(const std::vector<value> * values = std::get_if<std::vector<value>>(&in->right))
        {
            for(const value& candidate : *values)
            {
                truth_value match = compare_values(left,candidate,comparison_operator::equal);
                if(match == truth_value::true_value)
                    return match;
                if(match == truth_value::unknown)
                    result = match;
            }
        }
        else
        {
            const bound_select& query = *std::get<bound_subquery>(in->right).query;
            subquery_guard child(context_.make_subquery(query,input));
            check_subquery_schema(*child.pipeline,in->column.type);
            child.pipeline->open();
            while(std::optional<row> candidate = child.pipeline->next())
            {
                truth_value match = compare_values(left,single_value(*candidate,in->column.type),comparison_operator::equal);
                if(match == truth_value::true_value)
                    return match;
                if(match == truth_value::unknown)
                    result = match;
            }
        }
        return result;
    }
    const bound_like& like = std::get<bound_like>(predicate);
    value input_value = read_column(like.column,input);
    if(std::holds_alternative<std::monostate>(input_value))
        return truth_value::unknown;
    bool matches = like_matches(std::get<std::string>(input_value),like.pattern);
    return matches ? truth_value::true_value : truth_value::false_value;
}

void filter_executor::do_open()
{
    child_->open();
}

std::optional<row> filter_executor::do_next()
{
    while(std::optional<row> input = child_->next())
    {
        if(input->size() != columns_.size())
            throw db_error(error_code::internal_error,"filter row does not match its schema");
        truth_value result = truth_value::true_value;
        for(const bound_predicate& predicate : predicates_)
        {
            truth_value current = evaluate(predicate,*input);
            if(current == truth_value::false_value)
            {
                result = current;
                break;
            }
            if(current == truth_value::unknown)
                result = current;
        }
        if(result == truth_value::true_value)
            return input;
    }
    return std::nullopt;
}

void filter_executor::do_close() noexcept
{
    child_->close();
}

projection_executor::projection_executor(std::unique_ptr<executor> child,
    std::vector<std::size_t> ordinals,result_schema columns)
    : child_(std::move(child)),
      ordinals_(std::move(ordinals)),
      columns_(std::move(columns))
{
    if(!child_)
        throw db_error(error_code::invalid_argument,"projection requires a child executor");
    if(ordinals_.size() != columns_.size())
        throw db_error(error_code::invalid_argument,"projection schema has the wrong column count");
    const result_schema& input = child_->schema();
    for(std::size_t i = 0;i < ordinals_.size();++i)
    {
        if(ordinals_[i] >= input.size())
            throw db_error(error_code::invalid_argument,"projection column is outside its input schema");
        if(columns_[i].type != input[ordinals_[i]].type ||
           columns_[i].nullable != input[ordinals_[i]].nullable)
            throw db_error(error_code::invalid_argument,"projection schema does not match selected column");
    }
}

projection_executor::~projection_executor() noexcept
{
    close();
}

const result_schema& projection_executor::schema() const noexcept
{
    return columns_;
}

void projection_executor::do_open()
{
    child_->open();
}

std::optional<row> projection_executor::do_next()
{
    std::optional<row> input = child_->next();
    if(!input)
        return std::nullopt;
    if(input->size() != child_->schema().size())
        throw db_error(error_code::internal_error,"projection row does not match its schema");
    row result;
    result.reserve(ordinals_.size());
    for(std::size_t ordinal : ordinals_)
    {
        check_value_type((*input)[ordinal],child_->schema()[ordinal].type);
        result.push_back((*input)[ordinal]);
    }
    return result;
}

void projection_executor::do_close() noexcept
{
    child_->close();
}


/*
    CLASS : MUTATION SERVICE
    docs:
        All write paths use these methods and the caller's one statement_context.
        Borrow table/values/ctx until return; do not own or close the table lease.
        Before each row: preparing; immediately before physical writes: applying_row;
        after a complete change: increment completed_rows, then between_rows.
        Check encoding, business rules, resources and count overflow before writing.

    methods:
        insert : Encode a full row, insert, then return its RID and changed=true.
        update : Get the old row and compare with the full replacement. Equal values
                 return changed=false without writing/counting; NULL equals NULL here.
        erase  : Get/validate the old row, erase it, then count the completed change.
                 Missing records are errors; SQL zero rows comes from no target RIDs.

    errors:
        Planned business refusals preserve the current row and prior completed count.
        An unproven physical write failure is fatal/unknown at the engine boundary.
        S4: Implement validation, mutations and context transitions together.
*/

namespace
{

std::vector<std::size_t> resolve_index_ordinals(const table_schema& schema,const std::vector<column_id>& ids)
{
    std::vector<std::size_t> ordinals;
    ordinals.reserve(ids.size());
    for(column_id cid : ids)
    {
        auto it = std::find_if(schema.columns.begin(),schema.columns.end(),
                               [&](const column_schema& col){return col.id == cid;});
        if(it == schema.columns.end())
            throw db_error(error_code::invalid_format,"index column missing from table schema");
        ordinals.push_back(it->ordinal);
    }
    return ordinals;
}

std::optional<index_key> extract_row_key(const row& values,const std::vector<std::size_t>& ordinals)
{
    index_key key;
    key.reserve(ordinals.size());
    for(std::size_t ord : ordinals)
    {
        if(ord >= values.size())
            throw db_error(error_code::internal_error,"key column ordinal out of range");
        if(std::holds_alternative<std::monostate>(values[ord]))
            return std::nullopt;
        key.push_back(values[ord]);
    }
    return key;
}

} // namespace

struct mutation_service::cache
{
    struct index_entry_meta
    {
        index_id id = invalid_index_id;
        index_origin origin = index_origin::explicit_index;
        std::vector<std::size_t> ordinals;
        bool bloom_attempted = false;
        bool bloom_ready = false;
        blocked_bloom_filter bloom;
    };

    struct outgoing_fk_meta
    {
        std::vector<std::size_t> child_ordinals;
        table_id parent_table = invalid_table_id;
        index_id parent_pk_index = invalid_index_id;
        bool is_self = false;
        std::optional<table_lease> parent_lease;
    };

    struct incoming_fk_meta
    {
        table_id child_table = invalid_table_id;
        index_id child_fk_index = invalid_index_id;
        bool is_self = false;
        std::optional<table_lease> child_lease;
    };

    struct table_meta
    {
        std::vector<index_entry_meta> indexes;
        std::optional<std::size_t> pk_index_pos;
        std::vector<outgoing_fk_meta> outgoing_fks;
        bool incoming_loaded = false;
        std::vector<incoming_fk_meta> incoming_fks;
        std::uint64_t insert_ops = 0;
        bool bloom_disabled = false;
    };

    static std::uint64_t hash_index_key(const index_key& key) noexcept
    {
        std::uint64_t h = 0x9e3779b97f4a7c15ULL ^ static_cast<std::uint64_t>(key.size());
        for(const value& v : key)
            h = bloom_detail::hash_value(v, h);
        return h;
    }

    static std::uint64_t hash_raw_index_key(const std::byte* raw,
                                            const std::vector<column_spec>& cols,
                                            const std::vector<std::size_t>& offsets) noexcept
    {
        std::uint64_t h = 0x9e3779b97f4a7c15ULL ^ static_cast<std::uint64_t>(cols.size());
        for(std::size_t i = 0; i < cols.size(); ++i)
        {
            const std::byte* ptr = raw + offsets[i];
            switch(cols[i].type)
            {
                case data_type::INT:
                {
                    const auto v = static_cast<std::int32_t>(read_u32(ptr));
                    h = bloom_detail::hash_value(value{v}, h);
                    break;
                }
                case data_type::DATE:
                {
                    const date_value d{static_cast<std::int32_t>(read_u32(ptr))};
                    h = bloom_detail::hash_value(value{d}, h);
                    break;
                }
                case data_type::FLOAT:
                {
                    const std::uint64_t bits = read_u64(ptr);
                    double d = 0.0;
                    std::memcpy(&d, &bits, sizeof(d));
                    h = bloom_detail::hash_value(value{d}, h);
                    break;
                }
                case data_type::VARCHAR:
                {
                    const auto len = static_cast<std::uint16_t>(
                        static_cast<std::uint16_t>(ptr[0]) | (static_cast<std::uint16_t>(ptr[1]) << 8));
                    const std::uint64_t tag = 3; // std::string alternative index in value
                    const std::uint64_t seed = bloom_detail::splitmix64(h ^ (tag * 0x9e3779b97f4a7c15ULL));
                    h = bloom_detail::hash_bytes(ptr + 2, len, seed);
                    break;
                }
            }
        }
        return h;
    }

    static void maybe_init_bloom(table_lease& table, table_meta& meta, index_entry_meta& idx_meta)
    {
        if(meta.bloom_disabled || idx_meta.bloom_attempted || meta.insert_ops < 128)
            return;
        idx_meta.bloom_attempted = true;
        const bplus_tree& tree = table.index(idx_meta.id);
        const std::uint64_t existing = tree.entry_count();
        if(existing > 500'000)
            return;
        const auto& cols = tree.codec().columns();
        std::vector<std::size_t> offsets(cols.size(), 0);
        std::size_t off = (cols.size() + 7u) / 8u;
        for(std::size_t i = 0; i < cols.size(); ++i)
        {
            offsets[i] = off;
            switch(cols[i].type)
            {
                case data_type::INT:
                case data_type::DATE: off += 4; break;
                case data_type::FLOAT: off += 8; break;
                case data_type::VARCHAR: off += static_cast<std::size_t>(cols[i].max_length) + 2u; break;
            }
        }
        idx_meta.bloom.reset(std::max<std::size_t>(4096, static_cast<std::size_t>(existing) * 2),
                             2 * 1024 * 1024, 12);
        tree.for_each_raw_key([&](const std::byte* raw, std::uint32_t)
        {
            idx_meta.bloom.insert_hash(hash_raw_index_key(raw, cols, offsets));
        });
        idx_meta.bloom_ready = true;
    }

    static void invalidate_blooms(table_meta& meta) noexcept
    {
        meta.bloom_disabled = true;
        for(auto& idx : meta.indexes)
            idx.bloom_ready = false;
    }

    std::unordered_map<table_id,table_meta> tables;

    table_meta& get_table(table_lease& table,database_manager* catalog)
    {
        const table_schema& schema = table.schema();
        auto found = tables.find(schema.id);
        if(found != tables.end())
            return found->second;

        table_meta meta;
        meta.indexes.reserve(schema.indexes.size());
        for(const index_schema& idx : schema.indexes)
        {
            if(idx.state != index_state::ready)
                continue;
            std::size_t pos = meta.indexes.size();
            index_entry_meta em;
            em.id = idx.id;
            em.origin = idx.origin;
            em.ordinals = resolve_index_ordinals(schema,idx.columns);
            meta.indexes.push_back(std::move(em));
            if(schema.primary_key && schema.primary_key->index == idx.id)
                meta.pk_index_pos = pos;
        }
        if(schema.primary_key && !meta.pk_index_pos.has_value())
            throw db_error(error_code::invalid_format,"primary key index is missing or not ready");

        meta.outgoing_fks.reserve(schema.foreign_keys.size());
        for(const foreign_key_schema& fk : schema.foreign_keys)
        {
            outgoing_fk_meta out;
            out.child_ordinals = resolve_index_ordinals(schema,fk.child_columns);
            out.parent_table = fk.parent_table;
            out.is_self = (fk.parent_table == schema.id);
            if(out.is_self)
            {
                if(!schema.primary_key)
                    throw db_error(error_code::invalid_format,"self-referencing foreign key missing primary key");
                out.parent_pk_index = schema.primary_key->index;
            }
            else
            {
                if(!catalog)
                    throw db_error(error_code::internal_error,"catalog required to check foreign key");
                out.parent_lease.emplace(catalog->open_table(fk.parent_table));
                const table_schema& parent_schema = out.parent_lease->schema();
                if(!parent_schema.primary_key)
                    throw db_error(error_code::invalid_format,"foreign key parent missing primary key");
                out.parent_pk_index = parent_schema.primary_key->index;
            }
            meta.outgoing_fks.push_back(std::move(out));
        }

        return tables.emplace(schema.id,std::move(meta)).first->second;
    }

    void ensure_incoming_fks(table_lease& table,table_meta& meta,database_manager* catalog)
    {
        if(meta.incoming_loaded)
            return;
        const table_schema& schema = table.schema();
        if(!schema.primary_key)
        {
            meta.incoming_loaded = true;
            return;
        }
        if(!catalog)
        {
            // Check self-references even without catalog.
            for(const foreign_key_schema& fk : schema.foreign_keys)
            {
                if(fk.parent_table == schema.id)
                    meta.incoming_fks.push_back({schema.id,fk.child_index,true,std::nullopt});
            }
            meta.incoming_loaded = true;
            return;
        }

        for(const table_info& info : catalog->list_tables())
        {
            table_schema other = (info.id == schema.id) ? schema : catalog->describe_table(info.id);
            for(const foreign_key_schema& fk : other.foreign_keys)
            {
                if(fk.parent_table != schema.id)
                    continue;
                incoming_fk_meta inc;
                inc.child_table = other.id;
                inc.child_fk_index = fk.child_index;
                inc.is_self = (other.id == schema.id);
                if(!inc.is_self)
                    inc.child_lease.emplace(catalog->open_table(other.id));
                meta.incoming_fks.push_back(std::move(inc));
            }
        }
        meta.incoming_loaded = true;
    }
};

mutation_service::mutation_service(database_manager* catalog) : catalog_(catalog) {}
mutation_service::~mutation_service() noexcept = default;
mutation_service::mutation_service(mutation_service&&) noexcept = default;
mutation_service& mutation_service::operator=(mutation_service&&) noexcept = default;

mutation_result mutation_service::insert(table_lease& table, const row& values, statement_context& ctx)
{
    ctx.phase = statement_phase::preparing;
    record_file & records_ = table.records();
    const row_codec & codec_ = table.codec();
    record_bytes bytes_ = codec_.encode(values);
    if(ctx.completed_rows == std::numeric_limits<std::uint64_t>::max())
        throw db_error(
            error_code::resource_limit,
            "completed row count exhausted"
        );

    const table_schema& schema = table.schema();
    std::vector<std::pair<index_id,index_key>> index_inserts;
    cache::table_meta* table_meta_ptr = nullptr;
    if(!schema.indexes.empty() || schema.primary_key || !schema.foreign_keys.empty())
    {
        if(!cache_)
            cache_ = std::make_unique<cache>();
        cache::table_meta& meta = cache_->get_table(table,catalog_);
        table_meta_ptr = &meta;
        ++meta.insert_ops;

        std::optional<index_key> new_pk_key;
        if(meta.pk_index_pos.has_value())
        {
            auto& pk_meta = meta.indexes[*meta.pk_index_pos];
            new_pk_key = extract_row_key(values,pk_meta.ordinals);
            if(!new_pk_key)
                throw db_error(error_code::not_null_violation,"primary key column cannot be NULL");
            cache::maybe_init_bloom(table,meta,pk_meta);
            const bool maybe_exists = !pk_meta.bloom_ready ||
                pk_meta.bloom.might_contain_hash(cache::hash_index_key(*new_pk_key));
            if(maybe_exists && table.index(pk_meta.id).contains(*new_pk_key))
                throw db_error(error_code::duplicate_key,"duplicate primary key");
        }

        for(auto& idx_meta : meta.indexes)
        {
            if(idx_meta.origin != index_origin::unique)
                continue;
            std::optional<index_key> key = extract_row_key(values,idx_meta.ordinals);
            if(!key)
                continue;
            cache::maybe_init_bloom(table,meta,idx_meta);
            const bool maybe_exists = !idx_meta.bloom_ready ||
                idx_meta.bloom.might_contain_hash(cache::hash_index_key(*key));
            if(maybe_exists && table.index(idx_meta.id).contains(*key))
                throw db_error(error_code::duplicate_key,"duplicate unique key");
        }

        for(const auto& fk : meta.outgoing_fks)
        {
            std::optional<index_key> key = extract_row_key(values,fk.child_ordinals);
            if(!key)
                continue;
            bool ok = false;
            if(fk.is_self)
            {
                ok = (new_pk_key && *new_pk_key == *key) || table.index(fk.parent_pk_index).contains(*key);
            }
            else
            {
                ok = fk.parent_lease->index(fk.parent_pk_index).contains(*key);
            }
            if(!ok)
                throw db_error(error_code::foreign_key_violation,"foreign key parent row does not exist");
        }

        index_inserts.reserve(meta.indexes.size());
        for(const auto& idx_meta : meta.indexes)
        {
            std::optional<index_key> key = extract_row_key(values,idx_meta.ordinals);
            if(key)
                index_inserts.emplace_back(idx_meta.id,std::move(*key));
        }
    }

    ctx.phase = statement_phase::applying_row;
    rid id_ = records_.insert(bytes_);
    for(const auto& entry : index_inserts)
        table.index(entry.first).insert(entry.second,id_);
    if(table_meta_ptr && !table_meta_ptr->bloom_disabled)
    {
        for(const auto& entry : index_inserts)
        {
            for(auto& idx_meta : table_meta_ptr->indexes)
                if(idx_meta.id == entry.first && idx_meta.bloom_ready)
                    idx_meta.bloom.insert_hash(cache::hash_index_key(entry.second));
        }
    }
    ctx.completed_rows += 1;
    ctx.phase = statement_phase::between_rows;
    return {id_,true};
}


mutation_result mutation_service::update(table_lease& table, rid id, const row& replacement, statement_context& ctx)
{
    ctx.phase = statement_phase::preparing;
    record_file & records_ = table.records();
    const row_codec & codec_ = table.codec();
    row old_ = codec_.decode(records_.get(id));
    record_bytes bytes_ = codec_.encode(replacement);
    if(old_ == replacement)
    {
        ctx.phase = statement_phase::between_rows;
        return {id,false};
    }
    if(ctx.completed_rows == std::numeric_limits<std::uint64_t>::max())
        throw db_error(
            error_code::resource_limit,
            "completed row count exhausted"
        );

    const table_schema& schema = table.schema();
    struct index_diff
    {
        index_id id = invalid_index_id;
        std::optional<index_key> old_key;
        std::optional<index_key> new_key;
    };
    std::vector<index_diff> diffs;

    if(!schema.indexes.empty() || schema.primary_key || !schema.foreign_keys.empty())
    {
        if(!cache_)
            cache_ = std::make_unique<cache>();
        cache::table_meta& meta = cache_->get_table(table,catalog_);
        cache::invalidate_blooms(meta);

        std::optional<index_key> old_pk_key;
        std::optional<index_key> new_pk_key;
        if(meta.pk_index_pos.has_value())
        {
            const auto& pk_meta = meta.indexes[*meta.pk_index_pos];
            old_pk_key = extract_row_key(old_,pk_meta.ordinals);
            new_pk_key = extract_row_key(replacement,pk_meta.ordinals);
            if(!new_pk_key)
                throw db_error(error_code::not_null_violation,"primary key column cannot be NULL");
            if(old_pk_key != new_pk_key)
            {
                std::vector<rid> hits = table.index(pk_meta.id).find(*new_pk_key);
                for(const rid& hit : hits)
                    if(!(hit == id))
                        throw db_error(error_code::duplicate_key,"duplicate primary key");

                if(old_pk_key)
                {
                    cache_->ensure_incoming_fks(table,meta,catalog_);
                    for(const auto& inc : meta.incoming_fks)
                    {
                        const bplus_tree& child_tree = inc.is_self
                            ? table.index(inc.child_fk_index)
                            : inc.child_lease->index(inc.child_fk_index);
                        std::vector<rid> refs = child_tree.find(*old_pk_key);
                        for(const rid& ref_id : refs)
                        {
                            if(inc.is_self && ref_id == id)
                                continue;
                            throw db_error(error_code::foreign_key_violation,
                                           "cannot update primary key referenced by foreign key");
                        }
                    }
                }
            }
        }

        for(const auto& idx_meta : meta.indexes)
        {
            if(idx_meta.origin != index_origin::unique)
                continue;
            std::optional<index_key> old_uk = extract_row_key(old_,idx_meta.ordinals);
            std::optional<index_key> new_uk = extract_row_key(replacement,idx_meta.ordinals);
            if(new_uk && new_uk != old_uk)
            {
                std::vector<rid> hits = table.index(idx_meta.id).find(*new_uk);
                for(const rid& hit : hits)
                    if(!(hit == id))
                        throw db_error(error_code::duplicate_key,"duplicate unique key");
            }
        }

        for(const auto& fk : meta.outgoing_fks)
        {
            std::optional<index_key> new_fk = extract_row_key(replacement,fk.child_ordinals);
            if(!new_fk)
                continue;
            bool ok = false;
            if(fk.is_self)
            {
                if(new_pk_key && *new_pk_key == *new_fk)
                    ok = true;
                else
                {
                    std::vector<rid> hits = table.index(fk.parent_pk_index).find(*new_fk);
                    for(const rid& hit : hits)
                        if(!(hit == id))
                        {
                            ok = true;
                            break;
                        }
                }
            }
            else
            {
                ok = fk.parent_lease->index(fk.parent_pk_index).contains(*new_fk);
            }
            if(!ok)
                throw db_error(error_code::foreign_key_violation,"foreign key parent row does not exist");
        }

        diffs.reserve(meta.indexes.size());
        for(const auto& idx_meta : meta.indexes)
        {
            std::optional<index_key> old_k = extract_row_key(old_,idx_meta.ordinals);
            std::optional<index_key> new_k = extract_row_key(replacement,idx_meta.ordinals);
            if(old_k != new_k)
                diffs.push_back({idx_meta.id,std::move(old_k),std::move(new_k)});
        }
    }

    ctx.phase = statement_phase::applying_row;
    records_.update(id,bytes_);
    for(const auto& diff : diffs)
    {
        bplus_tree& tree = table.index(diff.id);
        if(diff.old_key && !tree.erase(*diff.old_key,id))
            throw db_error(error_code::internal_error,"missing index entry during update");
        if(diff.new_key)
            tree.insert(*diff.new_key,id);
    }
    ctx.completed_rows += 1;
    ctx.phase = statement_phase::between_rows;
    return {id,true};
}


mutation_result mutation_service::erase(table_lease& table, rid id, statement_context& ctx)
{
    ctx.phase = statement_phase::preparing;
    record_file & records_ = table.records();
    const row_codec & codec_ = table.codec();
    row old_ = codec_.decode(records_.get(id));
    if(ctx.completed_rows == std::numeric_limits<std::uint64_t>::max())
        throw db_error(
            error_code::resource_limit,
            "completed row count exhausted"
        );

    const table_schema& schema = table.schema();
    std::vector<std::pair<index_id,index_key>> index_erases;
    if(!schema.indexes.empty() || schema.primary_key || !schema.foreign_keys.empty())
    {
        if(!cache_)
            cache_ = std::make_unique<cache>();
        cache::table_meta& meta = cache_->get_table(table,catalog_);
        cache::invalidate_blooms(meta);

        if(meta.pk_index_pos.has_value())
        {
            const auto& pk_meta = meta.indexes[*meta.pk_index_pos];
            std::optional<index_key> old_pk_key = extract_row_key(old_,pk_meta.ordinals);
            if(old_pk_key)
            {
                cache_->ensure_incoming_fks(table,meta,catalog_);
                for(const auto& inc : meta.incoming_fks)
                {
                    const bplus_tree& child_tree = inc.is_self
                        ? table.index(inc.child_fk_index)
                        : inc.child_lease->index(inc.child_fk_index);
                    std::vector<rid> refs = child_tree.find(*old_pk_key);
                    for(const rid& ref_id : refs)
                    {
                        if(inc.is_self && ref_id == id)
                            continue;
                        throw db_error(error_code::foreign_key_violation,
                                       "cannot delete row referenced by foreign key");
                    }
                }
            }
        }

        index_erases.reserve(meta.indexes.size());
        for(const auto& idx_meta : meta.indexes)
        {
            std::optional<index_key> key = extract_row_key(old_,idx_meta.ordinals);
            if(key)
                index_erases.emplace_back(idx_meta.id,std::move(*key));
        }
    }

    ctx.phase = statement_phase::applying_row;
    for(const auto& entry : index_erases)
    {
        if(!table.index(entry.first).erase(entry.second,id))
            throw db_error(error_code::internal_error,"missing index entry during erase");
    }
    records_.erase(id);
    ctx.completed_rows += 1;
    ctx.phase = statement_phase::between_rows;
    return {id,true};
}





/*
    CLASS : RESULT SPOOL / RID SPOOL
    docs:
        Own bounded staging data, never references into a table or page.
        Step 4 supports memory staging only; excess budget -> resource_limit.
        Account for container/string storage as well as payload before allocation.
        Add disk spill, temporary-directory ownership and quotas in Step 8.

    methods:
        append             : Building state only; copy input, preserving result order.
        seal               : Finish result preparation before publishing any output.
        seal_sorted_unique : Sort/deduplicate RIDs before any UPDATE/DELETE mutation.
        next               : Sealed only; return owned data; stable nullopt at EOF.
        finalize           : Explicit idempotent cleanup; report failures before @ or
                             a successful DML result. Destructors only provide fallback.

    ownership:
        Constructors own schema/options and begin in building state.
        Move construction transfers ownership; moved-from objects may only destruct.
        Copying and move assignment are disabled. No database leases are retained.

    implementation:
        Both spools implement bounded memory storage and lifecycle checks.
        RID sorting and deduplication are in place; disk spill is not implemented.
*/

namespace
{

void add_spool_bytes(std::size_t& total,std::size_t count,std::size_t width,std::size_t limit)
{
    if(total > limit || count > (limit - total) / width)
        throw db_error(error_code::resource_limit,"spool memory limit exceeded");
    total += count * width;
}

std::size_t spool_row_bytes(const row& values,std::size_t limit,bool copying)
{
    std::size_t bytes = 0;
    add_spool_bytes(bytes,copying ? values.size() : values.capacity(),sizeof(value),limit);
    for(const value& input : values)
    {
        if(const std::string * text = std::get_if<std::string>(&input))
        {
            // Copy only the contents, not unused capacity reserved by the caller.
            std::size_t capacity = copying ? std::max(text->size(),std::string{}.capacity()) : text->capacity();
            add_spool_bytes(bytes,capacity,1,limit);
            add_spool_bytes(bytes,1,1,limit);
        }
    }
    return bytes;
}

std::filesystem::path next_spool_temp_file(const std::filesystem::path& dir,const char* prefix)
{
    static std::atomic<std::uint64_t> counter{0};
    std::filesystem::path base = dir.empty() ? std::filesystem::temp_directory_path() : dir;
    std::filesystem::create_directories(base);
    return base / (std::string(prefix) + "_" + std::to_string(++counter) + ".tmp");
}

std::size_t encoded_row_disk_bytes(const row& values) noexcept
{
    std::size_t total = 0;
    for(const value& v : values)
    {
        total += 1; // tag byte
        if(std::holds_alternative<std::int32_t>(v))
            total += sizeof(std::int32_t);
        else if(std::holds_alternative<double>(v))
            total += sizeof(double);
        else if(const std::string * s = std::get_if<std::string>(&v))
            total += sizeof(std::uint32_t) + s->size();
        else if(std::holds_alternative<date_value>(v))
            total += sizeof(std::int32_t);
    }
    return total;
}

void spool_write_exact(std::ostream& out,const void* data,std::size_t size,
                       const std::filesystem::path& path,const char* op)
{
    if(size == 0)
        return;
    out.write(static_cast<const char*>(data),static_cast<std::streamsize>(size));
    if(!out)
    {
        error_context ctx;
        ctx.operation = op;
        ctx.path = path.string();
        throw db_error(error_code::io_error,"failed writing spool spill file",std::move(ctx));
    }
}

bool spool_read_exact(std::istream& in,void* data,std::size_t size,
                      const std::filesystem::path& path,const char* op,bool allow_eof)
{
    if(size == 0)
        return true;
    in.read(static_cast<char*>(data),static_cast<std::streamsize>(size));
    if(in.gcount() == 0 && in.eof() && allow_eof)
        return false;
    if(!in || static_cast<std::size_t>(in.gcount()) != size)
    {
        error_context ctx;
        ctx.operation = op;
        ctx.path = path.string();
        throw db_error(error_code::io_error,"failed reading spool spill file",std::move(ctx));
    }
    return true;
}

void spool_write_row(std::ostream& out,const row& values,const std::filesystem::path& path)
{
    for(const value& v : values)
    {
        std::uint8_t tag = static_cast<std::uint8_t>(v.index());
        spool_write_exact(out,&tag,1,path,"result_spool.write");
        switch(tag)
        {
            case 0: break;
            case 1:
            {
                std::int32_t x = std::get<std::int32_t>(v);
                spool_write_exact(out,&x,sizeof(x),path,"result_spool.write");
                break;
            }
            case 2:
            {
                double x = std::get<double>(v);
                spool_write_exact(out,&x,sizeof(x),path,"result_spool.write");
                break;
            }
            case 3:
            {
                const std::string& s = std::get<std::string>(v);
                std::uint32_t len = static_cast<std::uint32_t>(s.size());
                spool_write_exact(out,&len,sizeof(len),path,"result_spool.write");
                spool_write_exact(out,s.data(),len,path,"result_spool.write");
                break;
            }
            case 4:
            {
                std::int32_t x = std::get<date_value>(v).encoded;
                spool_write_exact(out,&x,sizeof(x),path,"result_spool.write");
                break;
            }
            default:
                throw db_error(error_code::internal_error,"invalid value tag in result spool");
        }
    }
}

bool spool_read_row(std::istream& in,std::size_t col_count,row& out_row,const std::filesystem::path& path)
{
    out_row.resize(col_count);
    for(std::size_t i = 0;i < col_count;++i)
    {
        std::uint8_t tag = 0;
        if(!spool_read_exact(in,&tag,1,path,"result_spool.read",i == 0))
            return false;
        switch(tag)
        {
            case 0:
                out_row[i] = std::monostate{};
                break;
            case 1:
            {
                std::int32_t x = 0;
                spool_read_exact(in,&x,sizeof(x),path,"result_spool.read",false);
                out_row[i] = x;
                break;
            }
            case 2:
            {
                double x = 0.0;
                spool_read_exact(in,&x,sizeof(x),path,"result_spool.read",false);
                out_row[i] = x;
                break;
            }
            case 3:
            {
                std::uint32_t len = 0;
                spool_read_exact(in,&len,sizeof(len),path,"result_spool.read",false);
                std::string s(len,'\0');
                if(len > 0)
                    spool_read_exact(in,s.data(),len,path,"result_spool.read",false);
                out_row[i] = std::move(s);
                break;
            }
            case 4:
            {
                std::int32_t x = 0;
                spool_read_exact(in,&x,sizeof(x),path,"result_spool.read",false);
                out_row[i] = date_value{x};
                break;
            }
            default:
                throw db_error(error_code::invalid_format,"corrupt value tag in result spool spill file");
        }
    }
    return true;
}

} // namespace

struct result_spool::spill_state
{
    std::filesystem::path path;
    std::ofstream writer;
    std::ifstream reader;
    std::size_t disk_bytes = 0;
    std::uint64_t row_count = 0;
    std::uint64_t read_count = 0;

    void cleanup_best_effort() noexcept
    {
        try { writer.close(); } catch(...) {}
        try { reader.close(); } catch(...) {}
        if(!path.empty())
        {
            std::error_code ec;
            std::filesystem::remove(path,ec);
            path.clear();
        }
    }

    ~spill_state() noexcept
    {
        cleanup_best_effort();
    }
};

result_spool::result_spool(result_schema columns, spool_options options)
    : columns_(std::move(columns)),options_(std::move(options))
{
    add_spool_bytes(used_bytes_,columns_.capacity(),sizeof(result_column),options_.memory_limit_bytes);
    for(const result_column& column : columns_)
    {
        if(column.type != data_type::INT && column.type != data_type::FLOAT &&
           column.type != data_type::VARCHAR && column.type != data_type::DATE)
            throw db_error(error_code::invalid_argument,"invalid result spool column type");
        add_spool_bytes(used_bytes_,column.label.capacity(),1,options_.memory_limit_bytes);
        add_spool_bytes(used_bytes_,1,1,options_.memory_limit_bytes);
    }
}

result_spool::~result_spool() noexcept
{
    release_storage();
}

result_spool::result_spool(result_spool&& other) noexcept
    : columns_(std::move(other.columns_)),
      options_(std::move(other.options_)),
      rows_(std::move(other.rows_)),
      used_bytes_(other.used_bytes_),
      read_position_(other.read_position_),
      state_(other.state_),
      spill_(std::move(other.spill_))
{
    other.used_bytes_ = 0;
    other.read_position_ = 0;
    other.state_ = spool_state::moved;
}

const result_schema& result_spool::schema() const noexcept
{
    return columns_;
}


void result_spool::append(const row& values)
{
    if(state_ != spool_state::building)
        throw db_error(error_code::internal_error,"result spool is not building");
    try
    {
        if(values.size() != columns_.size())
            throw db_error(error_code::internal_error,"result row has the wrong column count");
        for(std::size_t i = 0;i < values.size();++i)
        {
            const value& input = values[i];
            if(std::holds_alternative<std::monostate>(input))
            {
                if(!columns_[i].nullable)
                    throw db_error(error_code::internal_error,"NULL in a non-nullable result column");
                continue;
            }
            bool matches = (columns_[i].type == data_type::INT && std::holds_alternative<std::int32_t>(input)) ||
                           (columns_[i].type == data_type::FLOAT && std::holds_alternative<double>(input)) ||
                           (columns_[i].type == data_type::VARCHAR && std::holds_alternative<std::string>(input)) ||
                           (columns_[i].type == data_type::DATE && std::holds_alternative<date_value>(input));
            if(!matches)
                throw db_error(error_code::internal_error,"result value does not match its column type");
            if(const double * number = std::get_if<double>(&input))
                if(!std::isfinite(*number))
                    throw db_error(error_code::internal_error,"non-finite result value");
        }

        auto spill_append = [&](const row& r)
        {
            if(!spill_)
            {
                spill_ = std::make_unique<spill_state>();
                spill_->path = next_spool_temp_file(options_.temp_directory,"idbs_result_spool");
                spill_->writer.open(spill_->path,std::ios::binary | std::ios::trunc);
                if(!spill_->writer)
                {
                    error_context ctx;
                    ctx.operation = "result_spool.open";
                    ctx.path = spill_->path.string();
                    throw db_error(error_code::io_error,"failed opening result spool spill file",std::move(ctx));
                }
                for(const row& buffered : rows_)
                {
                    std::size_t nb = encoded_row_disk_bytes(buffered);
                    if(nb > options_.disk_limit_bytes || spill_->disk_bytes > options_.disk_limit_bytes - nb)
                        throw db_error(error_code::resource_limit,"result spool disk limit exceeded");
                    spool_write_row(spill_->writer,buffered,spill_->path);
                    spill_->disk_bytes += nb;
                    ++spill_->row_count;
                }
                std::vector<row>{}.swap(rows_);
            }
            std::size_t nb = encoded_row_disk_bytes(r);
            if(nb > options_.disk_limit_bytes || spill_->disk_bytes > options_.disk_limit_bytes - nb)
                throw db_error(error_code::resource_limit,"result spool disk limit exceeded");
            spool_write_row(spill_->writer,r,spill_->path);
            spill_->disk_bytes += nb;
            ++spill_->row_count;
        };

        if(spill_)
        {
            spill_append(values);
            return;
        }

        std::size_t limit = options_.memory_limit_bytes;
        bool fits_memory = true;
        try
        {
            std::size_t peak = used_bytes_;
            add_spool_bytes(peak,spool_row_bytes(values,limit,true),1,limit);
            if(rows_.size() == rows_.max_size())
                throw db_error(error_code::resource_limit,"result spool row count exhausted");
            if(rows_.size() == rows_.capacity())
                add_spool_bytes(peak,rows_.size() + 1,sizeof(row),limit);
        }
        catch(const db_error& err)
        {
            if(err.code() == error_code::resource_limit && options_.disk_limit_bytes > 0)
                fits_memory = false;
            else
                throw;
        }

        if(!fits_memory)
        {
            spill_append(values);
            return;
        }

        row owned(values);
        std::size_t bytes = 0;
        std::size_t old_capacity = rows_.capacity();
        try
        {
            bytes = spool_row_bytes(owned,limit,false);
            std::size_t peak = used_bytes_;
            add_spool_bytes(peak,bytes,1,limit);
            if(rows_.size() == old_capacity)
            {
                std::size_t available = (limit - peak) / sizeof(row);
                std::size_t capacity = old_capacity > rows_.max_size() / 2 ? rows_.max_size() : old_capacity * 2;
                capacity = std::min(std::max(capacity,rows_.size() + 1),available);
                if(capacity <= rows_.size())
                    throw db_error(error_code::resource_limit,"result spool memory limit exceeded");
                rows_.reserve(capacity);
                add_spool_bytes(peak,rows_.capacity(),sizeof(row),limit);
            }
        }
        catch(const db_error& err)
        {
            if(err.code() == error_code::resource_limit && options_.disk_limit_bytes > 0)
            {
                spill_append(owned);
                return;
            }
            throw;
        }
        rows_.push_back(std::move(owned));
        used_bytes_ += (rows_.capacity() - old_capacity) * sizeof(row) + bytes;
    }
    catch(...)
    {
        release_storage();
        state_ = spool_state::failed;
        throw;
    }
}

void result_spool::seal()
{
    if(state_ != spool_state::building)
        throw db_error(error_code::internal_error,"result spool is not building");
    try
    {
        if(spill_)
        {
            spill_->writer.flush();
            if(!spill_->writer)
            {
                error_context ctx;
                ctx.operation = "result_spool.seal";
                ctx.path = spill_->path.string();
                throw db_error(error_code::io_error,"failed flushing result spool spill file",std::move(ctx));
            }
            spill_->writer.close();
            if(spill_->writer.fail())
            {
                error_context ctx;
                ctx.operation = "result_spool.close";
                ctx.path = spill_->path.string();
                throw db_error(error_code::io_error,"failed closing result spool spill file",std::move(ctx));
            }
            spill_->reader.open(spill_->path,std::ios::binary);
            if(!spill_->reader)
            {
                error_context ctx;
                ctx.operation = "result_spool.open_read";
                ctx.path = spill_->path.string();
                throw db_error(error_code::io_error,"failed opening result spool spill file for read",std::move(ctx));
            }
        }
        state_ = spool_state::sealed;
    }
    catch(...)
    {
        release_storage();
        state_ = spool_state::failed;
        throw;
    }
}

std::optional<row> result_spool::next()
{
    if(state_ == spool_state::exhausted)
        return std::nullopt;
    if(state_ != spool_state::sealed)
        throw db_error(error_code::internal_error,"result spool is not sealed");
    if(spill_)
    {
        if(spill_->read_count >= spill_->row_count)
        {
            state_ = spool_state::exhausted;
            return std::nullopt;
        }
        try
        {
            row r;
            if(!spool_read_row(spill_->reader,columns_.size(),r,spill_->path))
                throw db_error(error_code::invalid_format,"unexpected EOF in result spool spill file");
            ++spill_->read_count;
            return r;
        }
        catch(...)
        {
            release_storage();
            state_ = spool_state::failed;
            throw;
        }
    }
    if(read_position_ == rows_.size())
    {
        state_ = spool_state::exhausted;
        return std::nullopt;
    }
    return std::move(rows_[read_position_++]);
}

void result_spool::release_storage() noexcept
{
    std::vector<row>{}.swap(rows_);
    result_schema{}.swap(columns_);
    used_bytes_ = 0;
    read_position_ = 0;
    spill_.reset();
}

void result_spool::finalize()
{
    if(state_ == spool_state::moved)
        throw db_error(error_code::internal_error,"result spool has been moved");
    if(state_ == spool_state::finalized)
        return;
    std::exception_ptr cleanup_error;
    if(spill_)
    {
        if(spill_->writer.is_open())
            spill_->writer.close();
        if(spill_->reader.is_open())
            spill_->reader.close();
        if(!spill_->path.empty())
        {
            std::error_code ec;
            std::filesystem::remove(spill_->path,ec);
            if(ec)
            {
                error_context ctx;
                ctx.operation = "result_spool.finalize";
                ctx.path = spill_->path.string();
                ctx.os_error = ec.value();
                cleanup_error = std::make_exception_ptr(
                    db_error(error_code::io_error,"failed removing result spool spill file",std::move(ctx)));
            }
            else
            {
                spill_->path.clear();
            }
        }
    }
    release_storage();
    if(cleanup_error)
    {
        state_ = spool_state::failed;
        std::rethrow_exception(cleanup_error);
    }
    state_ = spool_state::finalized;
}

struct rid_spool::spill_state
{
    struct run_file
    {
        std::filesystem::path path;
        std::ifstream reader;
        std::optional<rid> head;

        bool advance()
        {
            std::uint64_t pid = 0;
            std::uint32_t sid = 0;
            if(!spool_read_exact(reader,&pid,sizeof(pid),path,"rid_spool.read",true))
            {
                head.reset();
                return false;
            }
            spool_read_exact(reader,&sid,sizeof(sid),path,"rid_spool.read",false);
            rid r;
            r.pid = pid;
            r.sid = sid;
            head = r;
            return true;
        }
    };

    std::vector<std::unique_ptr<run_file>> runs;
    std::size_t disk_bytes = 0;
    std::optional<rid> last_emitted;

    void cleanup_best_effort() noexcept
    {
        for(auto& r : runs)
        {
            if(!r) continue;
            try { r->reader.close(); } catch(...) {}
            if(!r->path.empty())
            {
                std::error_code ec;
                std::filesystem::remove(r->path,ec);
                r->path.clear();
            }
        }
        runs.clear();
    }

    ~spill_state() noexcept
    {
        cleanup_best_effort();
    }
};

rid_spool::rid_spool(spool_options options):options_(std::move(options))
{
}

rid_spool::~rid_spool() noexcept
{
    release_storage();
}

rid_spool::rid_spool(rid_spool&& other) noexcept
    : options_(std::move(other.options_)),
      ids_(std::move(other.ids_)),
      read_position_(other.read_position_),
      state_(other.state_),
      spill_(std::move(other.spill_))
{
    other.read_position_ = 0;
    other.state_ = spool_state::moved;
}

void rid_spool::append(rid id)
{
    if(state_ != spool_state::building)
        throw db_error(error_code::internal_error,"RID spool is not building");
    try
    {
        if(id.pid < first_record_data_page || id.pid == invalid_page_id || id.sid == invalid_slot_id)
            throw db_error(error_code::invalid_rid,"invalid RID in spool");
        if(ids_.size() == ids_.max_size())
            throw db_error(error_code::resource_limit,"RID spool count exhausted");

        auto flush_rid_run = [&]()
        {
            if(ids_.empty())
                return;
            std::sort(ids_.begin(),ids_.end(),[](const rid& left,const rid& right) noexcept
            {
                return left.pid < right.pid || (left.pid == right.pid && left.sid < right.sid);
            });
            ids_.erase(std::unique(ids_.begin(),ids_.end()),ids_.end());

            if(!spill_)
                spill_ = std::make_unique<spill_state>();
            constexpr std::size_t rid_disk_bytes = sizeof(std::uint64_t) + sizeof(std::uint32_t);
            if(ids_.size() > options_.disk_limit_bytes / rid_disk_bytes ||
               spill_->disk_bytes > options_.disk_limit_bytes - ids_.size() * rid_disk_bytes)
                throw db_error(error_code::resource_limit,"RID spool disk limit exceeded");

            auto run = std::make_unique<spill_state::run_file>();
            run->path = next_spool_temp_file(options_.temp_directory,"idbs_rid_run");
            {
                std::ofstream out(run->path,std::ios::binary | std::ios::trunc);
                if(!out)
                {
                    error_context ctx;
                    ctx.operation = "rid_spool.open";
                    ctx.path = run->path.string();
                    throw db_error(error_code::io_error,"failed opening RID spill run",std::move(ctx));
                }
                for(const rid& item : ids_)
                {
                    std::uint64_t pid = item.pid;
                    std::uint32_t sid = item.sid;
                    spool_write_exact(out,&pid,sizeof(pid),run->path,"rid_spool.write");
                    spool_write_exact(out,&sid,sizeof(sid),run->path,"rid_spool.write");
                }
                out.flush();
                if(!out)
                {
                    error_context ctx;
                    ctx.operation = "rid_spool.flush";
                    ctx.path = run->path.string();
                    throw db_error(error_code::io_error,"failed flushing RID spill run",std::move(ctx));
                }
            }
            spill_->disk_bytes += ids_.size() * rid_disk_bytes;
            spill_->runs.push_back(std::move(run));
            ids_.clear();
        };

        if(ids_.size() == ids_.capacity())
        {
            std::size_t limit = options_.memory_limit_bytes;
            bool need_spill = false;
            try
            {
                std::size_t peak = 0;
                add_spool_bytes(peak,ids_.capacity(),sizeof(rid),limit);
                std::size_t available = (limit - peak) / sizeof(rid);
                std::size_t capacity = ids_.capacity() > ids_.max_size() / 2 ? ids_.max_size() : ids_.capacity() * 2;
                capacity = std::min(std::max(capacity,ids_.size() + 1),available);
                if(capacity <= ids_.size())
                    throw db_error(error_code::resource_limit,"RID spool memory limit exceeded");
                ids_.reserve(capacity);
                add_spool_bytes(peak,ids_.capacity(),sizeof(rid),limit);
            }
            catch(const db_error& err)
            {
                if(err.code() == error_code::resource_limit && options_.disk_limit_bytes > 0)
                    need_spill = true;
                else
                    throw;
            }
            if(need_spill)
            {
                if(!ids_.empty())
                {
                    flush_rid_run();
                }
                else
                {
                    // Even a single RID didn't fit in memory_limit_bytes: spill directly.
                    ids_.push_back(id);
                    flush_rid_run();
                    return;
                }
            }
        }
        ids_.push_back(id);
    }
    catch(...)
    {
        release_storage();
        state_ = spool_state::failed;
        throw;
    }
}

void rid_spool::seal_sorted_unique()
{
    if(state_ != spool_state::building)
        throw db_error(error_code::internal_error,"RID spool is not building");
    try
    {
        if(spill_)
        {
            if(!ids_.empty())
            {
                std::sort(ids_.begin(),ids_.end(),[](const rid& left,const rid& right) noexcept
                {
                    return left.pid < right.pid || (left.pid == right.pid && left.sid < right.sid);
                });
                ids_.erase(std::unique(ids_.begin(),ids_.end()),ids_.end());
                constexpr std::size_t rid_disk_bytes = sizeof(std::uint64_t) + sizeof(std::uint32_t);
                if(ids_.size() > options_.disk_limit_bytes / rid_disk_bytes ||
                   spill_->disk_bytes > options_.disk_limit_bytes - ids_.size() * rid_disk_bytes)
                    throw db_error(error_code::resource_limit,"RID spool disk limit exceeded");

                auto run = std::make_unique<spill_state::run_file>();
                run->path = next_spool_temp_file(options_.temp_directory,"idbs_rid_run");
                {
                    std::ofstream out(run->path,std::ios::binary | std::ios::trunc);
                    if(!out)
                    {
                        error_context ctx;
                        ctx.operation = "rid_spool.open";
                        ctx.path = run->path.string();
                        throw db_error(error_code::io_error,"failed opening RID spill run",std::move(ctx));
                    }
                    for(const rid& item : ids_)
                    {
                        std::uint64_t pid = item.pid;
                        std::uint32_t sid = item.sid;
                        spool_write_exact(out,&pid,sizeof(pid),run->path,"rid_spool.write");
                        spool_write_exact(out,&sid,sizeof(sid),run->path,"rid_spool.write");
                    }
                    out.flush();
                    if(!out)
                    {
                        error_context ctx;
                        ctx.operation = "rid_spool.flush";
                        ctx.path = run->path.string();
                        throw db_error(error_code::io_error,"failed flushing RID spill run",std::move(ctx));
                    }
                }
                spill_->disk_bytes += ids_.size() * rid_disk_bytes;
                spill_->runs.push_back(std::move(run));
                std::vector<rid>{}.swap(ids_);
            }
            for(auto& run : spill_->runs)
            {
                run->reader.open(run->path,std::ios::binary);
                if(!run->reader)
                {
                    error_context ctx;
                    ctx.operation = "rid_spool.open_read";
                    ctx.path = run->path.string();
                    throw db_error(error_code::io_error,"failed opening RID spill run for read",std::move(ctx));
                }
                run->advance();
            }
        }
        else
        {
            std::sort(ids_.begin(),ids_.end(),[](const rid& left,const rid& right) noexcept
            {
                return left.pid < right.pid || (left.pid == right.pid && left.sid < right.sid);
            });
            ids_.erase(std::unique(ids_.begin(),ids_.end()),ids_.end());
        }
        state_ = spool_state::sealed;
    }
    catch(...)
    {
        release_storage();
        state_ = spool_state::failed;
        throw;
    }
}

std::optional<rid> rid_spool::next()
{
    if(state_ == spool_state::exhausted)
        return std::nullopt;
    if(state_ != spool_state::sealed)
        throw db_error(error_code::internal_error,"RID spool is not sealed");
    if(spill_)
    {
        try
        {
            while(true)
            {
                std::size_t best = spill_->runs.size();
                for(std::size_t i = 0;i < spill_->runs.size();++i)
                {
                    if(!spill_->runs[i]->head.has_value())
                        continue;
                    if(best == spill_->runs.size())
                    {
                        best = i;
                    }
                    else
                    {
                        const rid& a = *spill_->runs[i]->head;
                        const rid& b = *spill_->runs[best]->head;
                        if(a.pid < b.pid || (a.pid == b.pid && a.sid < b.sid))
                            best = i;
                    }
                }
                if(best == spill_->runs.size())
                {
                    state_ = spool_state::exhausted;
                    return std::nullopt;
                }
                rid chosen = *spill_->runs[best]->head;
                spill_->runs[best]->advance();
                if(spill_->last_emitted && *spill_->last_emitted == chosen)
                    continue;
                spill_->last_emitted = chosen;
                return chosen;
            }
        }
        catch(...)
        {
            release_storage();
            state_ = spool_state::failed;
            throw;
        }
    }
    if(read_position_ == ids_.size())
    {
        state_ = spool_state::exhausted;
        return std::nullopt;
    }
    return ids_[read_position_++];
}

void rid_spool::release_storage() noexcept
{
    std::vector<rid>{}.swap(ids_);
    read_position_ = 0;
    spill_.reset();
}

void rid_spool::finalize()
{
    if(state_ == spool_state::moved)
        throw db_error(error_code::internal_error,"RID spool has been moved");
    if(state_ == spool_state::finalized)
        return;
    std::exception_ptr cleanup_error;
    if(spill_)
    {
        for(auto& run : spill_->runs)
        {
            if(!run) continue;
            if(run->reader.is_open())
                run->reader.close();
            if(!run->path.empty())
            {
                std::error_code ec;
                std::filesystem::remove(run->path,ec);
                if(ec && !cleanup_error)
                {
                    error_context ctx;
                    ctx.operation = "rid_spool.finalize";
                    ctx.path = run->path.string();
                    ctx.os_error = ec.value();
                    cleanup_error = std::make_exception_ptr(
                        db_error(error_code::io_error,"failed removing RID spill run",std::move(ctx)));
                }
                else if(!ec)
                {
                    run->path.clear();
                }
            }
        }
    }
    release_storage();
    if(cleanup_error)
    {
        state_ = spool_state::failed;
        std::rethrow_exception(cleanup_error);
    }
    state_ = spool_state::finalized;
}

/*
    CLASS : IMPORT SERVICE
    docs:
        Stream delimited text line-by-line into a target table through mutation_service.
        Preserve ctx.input_path and one-based ctx.input_line without overwriting
        low-level storage error_context.path.
*/

namespace
{

std::int32_t parse_import_int(std::string_view field)
{
    if(field.empty())
        throw db_error(error_code::type_mismatch,"empty INT field in import");
    std::size_t pos = 0;
    bool negative = false;
    if(field[0] == '-' || field[0] == '+')
    {
        negative = (field[0] == '-');
        pos = 1;
        if(pos == field.size())
            throw db_error(error_code::type_mismatch,"invalid INT field in import");
    }
    std::uint64_t limit = negative
        ? static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) + 1u
        : static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());
    std::uint64_t acc = 0;
    for(;pos < field.size();++pos)
    {
        char ch = field[pos];
        if(ch < '0' || ch > '9')
            throw db_error(error_code::type_mismatch,"invalid INT field in import");
        std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
        if(acc > (limit - digit) / 10u)
            throw db_error(error_code::value_out_of_range,"INT field out of range in import");
        acc = acc * 10u + digit;
    }
    if(negative)
    {
        if(acc == static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) + 1u)
            return std::numeric_limits<std::int32_t>::min();
        return -static_cast<std::int32_t>(acc);
    }
    return static_cast<std::int32_t>(acc);
}

double parse_import_float(std::string_view field)
{
    if(field.empty())
        throw db_error(error_code::type_mismatch,"empty FLOAT field in import");
    // Reject leading/trailing whitespace so malformed tokens don't slip past strtod.
    if(field.front() == ' ' || field.front() == '\t' || field.back() == ' ' || field.back() == '\t')
        throw db_error(error_code::type_mismatch,"whitespace in FLOAT field in import");
    char stack_buf[128];
    std::string heap_copy;
    const char* cstr = nullptr;
    if(field.size() < sizeof(stack_buf))
    {
        std::memcpy(stack_buf,field.data(),field.size());
        stack_buf[field.size()] = '\0';
        cstr = stack_buf;
    }
    else
    {
        heap_copy.assign(field.data(),field.size());
        cstr = heap_copy.c_str();
    }
    char* end = nullptr;
    errno = 0;
    double val = std::strtod(cstr,&end);
    if(end != cstr + field.size())
        throw db_error(error_code::type_mismatch,"invalid FLOAT field in import");
    if(errno == ERANGE || !std::isfinite(val))
        throw db_error(error_code::value_out_of_range,"FLOAT field out of range in import");
    return val;
}

// ---------- Bulk import helpers (raw key encoding, FK sorted cache, external sort + bulk load) ----------

std::vector<std::size_t> compute_key_col_offsets(const std::vector<column_spec>& cols)
{
    std::vector<std::size_t> offsets(cols.size(),0);
    std::size_t off = (cols.size() + 7u) / 8u;
    for(std::size_t i = 0;i < cols.size();++i)
    {
        offsets[i] = off;
        switch(cols[i].type)
        {
            case data_type::INT:
            case data_type::DATE:
                off += 4;
                break;
            case data_type::FLOAT:
                off += 8;
                break;
            case data_type::VARCHAR:
                off += static_cast<std::size_t>(cols[i].max_length) + 2u;
                break;
        }
    }
    return offsets;
}

bool encode_raw_index_key(const row& r,
                          const std::vector<std::size_t>& ordinals,
                          const std::vector<column_spec>& cols,
                          const std::vector<std::size_t>& offsets,
                          std::uint32_t key_size,
                          std::byte* out)
{
    std::memset(out,0,key_size);
    for(std::size_t i = 0;i < ordinals.size();++i)
    {
        const value& v = r[ordinals[i]];
        if(std::holds_alternative<std::monostate>(v))
            return false;
        std::byte* dst = out + offsets[i];
        switch(cols[i].type)
        {
            case data_type::INT:
                write_u32(dst,static_cast<std::uint32_t>(std::get<std::int32_t>(v)));
                break;
            case data_type::DATE:
                write_u32(dst,static_cast<std::uint32_t>(std::get<date_value>(v).encoded));
                break;
            case data_type::FLOAT:
            {
                const double d = std::get<double>(v);
                std::uint64_t bits = 0;
                std::memcpy(&bits,&d,sizeof(bits));
                write_u64(dst,bits);
                break;
            }
            case data_type::VARCHAR:
            {
                const std::string& s = std::get<std::string>(v);
                const auto len = static_cast<std::uint16_t>(s.size());
                dst[0] = static_cast<std::byte>(len & 0xffu);
                dst[1] = static_cast<std::byte>((len >> 8) & 0xffu);
                if(len > 0)
                    std::memcpy(dst + 2,s.data(),len);
                break;
            }
        }
    }
    return true;
}

int compare_raw_key_bytes(const std::byte* lhs,
                          const std::byte* rhs,
                          const std::vector<column_spec>& cols,
                          const std::vector<std::size_t>& offsets) noexcept
{
    for(std::size_t i = 0;i < cols.size();++i)
    {
        const std::byte* lp = lhs + offsets[i];
        const std::byte* rp = rhs + offsets[i];
        switch(cols[i].type)
        {
            case data_type::INT:
            case data_type::DATE:
            {
                const auto lv = static_cast<std::int32_t>(read_u32(lp));
                const auto rv = static_cast<std::int32_t>(read_u32(rp));
                if(lv < rv) return -1;
                if(lv > rv) return 1;
                break;
            }
            case data_type::FLOAT:
            {
                const std::uint64_t lb = read_u64(lp);
                const std::uint64_t rb = read_u64(rp);
                double lv = 0.0, rv = 0.0;
                std::memcpy(&lv,&lb,sizeof(lv));
                std::memcpy(&rv,&rb,sizeof(rv));
                if(lv < rv) return -1;
                if(lv > rv) return 1;
                break;
            }
            case data_type::VARCHAR:
            {
                const auto llen = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(lp[0]) | (static_cast<std::uint16_t>(lp[1]) << 8));
                const auto rlen = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(rp[0]) | (static_cast<std::uint16_t>(rp[1]) << 8));
                const std::string_view lsv(reinterpret_cast<const char*>(lp + 2),llen);
                const std::string_view rsv(reinterpret_cast<const char*>(rp + 2),rlen);
                const int cmp = lsv.compare(rsv);
                if(cmp < 0) return -1;
                if(cmp > 0) return 1;
                break;
            }
        }
    }
    return 0;
}

int compare_raw_entry_bytes(const std::byte* lhs,
                            const std::byte* rhs,
                            std::uint32_t key_size,
                            const std::vector<column_spec>& cols,
                            const std::vector<std::size_t>& offsets) noexcept
{
    const int kc = compare_raw_key_bytes(lhs,rhs,cols,offsets);
    if(kc != 0)
        return kc;
    const page_id lpid = read_u64(lhs + key_size);
    const page_id rpid = read_u64(rhs + key_size);
    if(lpid < rpid) return -1;
    if(lpid > rpid) return 1;
    const slot_id lsid = read_u32(lhs + key_size + 8);
    const slot_id rsid = read_u32(rhs + key_size + 8);
    if(lsid < rsid) return -1;
    if(lsid > rsid) return 1;
    return 0;
}

inline std::uint64_t pack_int2_key(std::int32_t a,std::int32_t b) noexcept
{
    const auto ua = static_cast<std::uint32_t>(a) ^ 0x80000000u;
    const auto ub = static_cast<std::uint32_t>(b) ^ 0x80000000u;
    return (static_cast<std::uint64_t>(ua) << 32) | static_cast<std::uint64_t>(ub);
}

struct fk_parent_checker
{
    enum class lookup_mode { int1_vec, int2_vec, tree_lookup };

    std::vector<std::size_t> child_ordinals;
    std::optional<table_lease> parent_lease;
    index_id parent_pk_index = invalid_index_id;
    lookup_mode mode = lookup_mode::tree_lookup;
    std::vector<std::int32_t> int1_keys;
    std::vector<std::uint64_t> int2_keys;
    bool has_last_ok = false;
    std::int32_t last_int1 = 0;
    std::uint64_t last_int2 = 0;

    bool check(const row& r)
    {
        if(mode == lookup_mode::int1_vec)
        {
            const value& v = r[child_ordinals[0]];
            if(std::holds_alternative<std::monostate>(v))
                return true;
            const std::int32_t k = std::get<std::int32_t>(v);
            if(has_last_ok && k == last_int1)
                return true;
            if(!std::binary_search(int1_keys.begin(),int1_keys.end(),k))
                return false;
            has_last_ok = true;
            last_int1 = k;
            return true;
        }
        if(mode == lookup_mode::int2_vec)
        {
            const value& v0 = r[child_ordinals[0]];
            const value& v1 = r[child_ordinals[1]];
            if(std::holds_alternative<std::monostate>(v0) || std::holds_alternative<std::monostate>(v1))
                return true;
            const std::uint64_t k = pack_int2_key(std::get<std::int32_t>(v0),std::get<std::int32_t>(v1));
            if(has_last_ok && k == last_int2)
                return true;
            if(!std::binary_search(int2_keys.begin(),int2_keys.end(),k))
                return false;
            has_last_ok = true;
            last_int2 = k;
            return true;
        }
        std::optional<index_key> key = extract_row_key(r,child_ordinals);
        if(!key)
            return true;
        return parent_lease->index(parent_pk_index).contains(*key);
    }
};

struct bulk_index_collector
{
    index_id id = invalid_index_id;
    index_origin origin = index_origin::explicit_index;
    std::vector<std::size_t> ordinals;
    std::vector<column_spec> cols;
    std::vector<std::size_t> offsets;
    std::uint32_t key_size = 0;
    std::size_t stride = 0;
    std::size_t run_budget_bytes = 4 * 1024 * 1024;
    std::filesystem::path temp_dir;

    std::vector<std::byte> mem_buf;
    std::vector<std::filesystem::path> run_files;
    bool run_sorted = true;
    std::vector<std::byte> last_item;
    bool has_last_item = false;

    std::vector<std::byte> last_unique_key;
    std::vector<std::vector<std::byte>> group_unique_keys;
    bool has_last_unique = false;

    ~bulk_index_collector() noexcept
    {
        cleanup_runs();
    }

    void cleanup_runs() noexcept
    {
        for(const auto& p : run_files)
        {
            std::error_code ec;
            std::filesystem::remove(p,ec);
        }
        run_files.clear();
    }

    static std::filesystem::path make_temp_path(const std::filesystem::path& dir)
    {
        static std::atomic<std::uint64_t> counter{0};
        std::filesystem::path base = dir.empty() ? std::filesystem::temp_directory_path() : dir;
        std::filesystem::create_directories(base);
        const std::uint64_t seq = ++counter;
        return base / ("idbs_bulk_idx_" + std::to_string(seq) + ".tmp");
    }

    int compare_first_col(const std::byte* lhs,const std::byte* rhs) const noexcept
    {
        const std::byte* lp = lhs + offsets[0];
        const std::byte* rp = rhs + offsets[0];
        switch(cols[0].type)
        {
            case data_type::INT:
            case data_type::DATE:
            {
                const auto lv = static_cast<std::int32_t>(read_u32(lp));
                const auto rv = static_cast<std::int32_t>(read_u32(rp));
                return lv < rv ? -1 : (lv > rv ? 1 : 0);
            }
            case data_type::FLOAT:
            {
                const std::uint64_t lb = read_u64(lp);
                const std::uint64_t rb = read_u64(rp);
                double lv = 0.0, rv = 0.0;
                std::memcpy(&lv,&lb,sizeof(lv));
                std::memcpy(&rv,&rb,sizeof(rv));
                return lv < rv ? -1 : (lv > rv ? 1 : 0);
            }
            case data_type::VARCHAR:
            {
                const auto llen = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(lp[0]) | (static_cast<std::uint16_t>(lp[1]) << 8));
                const auto rlen = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(rp[0]) | (static_cast<std::uint16_t>(rp[1]) << 8));
                const std::string_view lsv(reinterpret_cast<const char*>(lp + 2),llen);
                const std::string_view rsv(reinterpret_cast<const char*>(rp + 2),rlen);
                const int cmp = lsv.compare(rsv);
                return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
            }
        }
        return 0;
    }

    bool check_monotonic_unique(const std::byte* raw_key) const noexcept
    {
        if(!has_last_unique)
            return true;
        if(cols.size() == 1)
            return compare_first_col(raw_key,last_unique_key.data()) > 0;
        const int c0 = compare_first_col(raw_key,last_unique_key.data());
        if(c0 > 0)
            return true;
        if(c0 < 0 || group_unique_keys.size() >= 256)
            return false;
        for(const auto& existing : group_unique_keys)
            if(compare_raw_key_bytes(raw_key,existing.data(),cols,offsets) == 0)
                return false;
        return true;
    }

    void record_unique_key(const std::byte* raw_key)
    {
        if(cols.size() > 1)
        {
            if(!has_last_unique || compare_first_col(raw_key,last_unique_key.data()) > 0)
                group_unique_keys.clear();
            group_unique_keys.emplace_back(raw_key,raw_key + key_size);
        }
        last_unique_key.assign(raw_key,raw_key + key_size);
        has_last_unique = true;
    }

    void flush_run()
    {
        if(mem_buf.empty())
            return;
        const std::size_t count = mem_buf.size() / stride;
        std::filesystem::path run_path = make_temp_path(temp_dir);
        std::ofstream out(run_path,std::ios::binary | std::ios::trunc);
        if(!out)
        {
            error_context ec;
            ec.operation = "import.bulk.open";
            ec.path = run_path.string();
            throw db_error(error_code::io_error,"failed creating bulk index run file",std::move(ec));
        }
        std::vector<char> io_buf(64 * 1024);
        out.rdbuf()->pubsetbuf(io_buf.data(),static_cast<std::streamsize>(io_buf.size()));

        if(run_sorted)
        {
            out.write(reinterpret_cast<const char*>(mem_buf.data()),
                      static_cast<std::streamsize>(mem_buf.size()));
        }
        else
        {
            std::vector<std::uint32_t> order(count);
            for(std::size_t i = 0;i < count;++i)
                order[i] = static_cast<std::uint32_t>(i);
            std::sort(order.begin(),order.end(),[&](std::uint32_t a,std::uint32_t b)
            {
                return compare_raw_entry_bytes(
                    mem_buf.data() + static_cast<std::size_t>(a) * stride,
                    mem_buf.data() + static_cast<std::size_t>(b) * stride,
                    key_size,cols,offsets) < 0;
            });
            for(std::uint32_t idx : order)
            {
                out.write(reinterpret_cast<const char*>(mem_buf.data() + static_cast<std::size_t>(idx) * stride),
                          static_cast<std::streamsize>(stride));
            }
        }
        out.flush();
        if(!out)
        {
            error_context ec;
            ec.operation = "import.bulk.write";
            ec.path = run_path.string();
            throw db_error(error_code::io_error,"failed writing bulk index run file",std::move(ec));
        }
        run_files.push_back(std::move(run_path));
        mem_buf.clear();
        run_sorted = true;
        has_last_item = false;
    }

    void append(const std::byte* raw_key,rid id_val)
    {
        if(mem_buf.size() + stride > run_budget_bytes && !mem_buf.empty())
            flush_run();

        const std::size_t old_sz = mem_buf.size();
        mem_buf.resize(old_sz + stride);
        std::byte* dst = mem_buf.data() + old_sz;
        std::memcpy(dst,raw_key,key_size);
        write_u64(dst + key_size,id_val.pid);
        write_u32(dst + key_size + 8,id_val.sid);

        if(run_sorted && has_last_item)
        {
            if(compare_raw_entry_bytes(last_item.data(),dst,key_size,cols,offsets) >= 0)
                run_sorted = false;
        }
        if(run_sorted)
        {
            last_item.assign(dst,dst + stride);
            has_last_item = true;
        }
    }

    void finish_into_tree(bplus_tree& tree)
    {
        if(run_files.empty())
        {
            if(mem_buf.empty())
                return;
            const std::size_t count = mem_buf.size() / stride;
            if(run_sorted)
            {
                std::size_t pos = 0;
                tree.bulk_load_empty([&](std::byte* key_out,rid& rid_out) -> bool
                {
                    if(pos >= count)
                        return false;
                    const std::byte* src = mem_buf.data() + pos * stride;
                    std::memcpy(key_out,src,key_size);
                    rid_out.pid = read_u64(src + key_size);
                    rid_out.sid = read_u32(src + key_size + 8);
                    ++pos;
                    return true;
                });
            }
            else
            {
                std::vector<std::uint32_t> order(count);
                for(std::size_t i = 0;i < count;++i)
                    order[i] = static_cast<std::uint32_t>(i);
                std::sort(order.begin(),order.end(),[&](std::uint32_t a,std::uint32_t b)
                {
                    return compare_raw_entry_bytes(
                        mem_buf.data() + static_cast<std::size_t>(a) * stride,
                        mem_buf.data() + static_cast<std::size_t>(b) * stride,
                        key_size,cols,offsets) < 0;
                });
                std::size_t pos = 0;
                tree.bulk_load_empty([&](std::byte* key_out,rid& rid_out) -> bool
                {
                    if(pos >= count)
                        return false;
                    const std::byte* src = mem_buf.data() + static_cast<std::size_t>(order[pos]) * stride;
                    std::memcpy(key_out,src,key_size);
                    rid_out.pid = read_u64(src + key_size);
                    rid_out.sid = read_u32(src + key_size + 8);
                    ++pos;
                    return true;
                });
            }
            mem_buf.clear();
            mem_buf.shrink_to_fit();
            return;
        }

        if(!mem_buf.empty())
            flush_run();
        mem_buf.clear();
        mem_buf.shrink_to_fit();

        struct run_reader
        {
            std::ifstream stream;
            std::vector<char> io_buf;
            std::vector<std::byte> head;
            bool valid = false;

            explicit run_reader(const std::filesystem::path& path,std::size_t stride_bytes)
                : io_buf(32 * 1024), head(stride_bytes)
            {
                stream.rdbuf()->pubsetbuf(io_buf.data(),static_cast<std::streamsize>(io_buf.size()));
                stream.open(path,std::ios::binary);
                if(!stream)
                {
                    error_context ec;
                    ec.operation = "import.bulk.read_open";
                    ec.path = path.string();
                    throw db_error(error_code::io_error,"failed opening bulk index run file",std::move(ec));
                }
                advance(stride_bytes);
            }

            void advance(std::size_t stride_bytes)
            {
                stream.read(reinterpret_cast<char*>(head.data()),static_cast<std::streamsize>(stride_bytes));
                if(stream.gcount() == static_cast<std::streamsize>(stride_bytes))
                {
                    valid = true;
                    return;
                }
                if(stream.gcount() == 0 && stream.eof())
                {
                    valid = false;
                    return;
                }
                throw db_error(error_code::io_error,"truncated bulk index run file");
            }
        };

        std::vector<std::unique_ptr<run_reader>> readers;
        readers.reserve(run_files.size());
        for(const auto& p : run_files)
            readers.push_back(std::make_unique<run_reader>(p,stride));

        auto cmp_idx = [&](std::size_t a,std::size_t b)
        {
            return compare_raw_entry_bytes(
                readers[a]->head.data(),readers[b]->head.data(),
                key_size,cols,offsets) > 0; // min-heap
        };
        std::priority_queue<std::size_t,std::vector<std::size_t>,decltype(cmp_idx)> heap(cmp_idx);
        for(std::size_t i = 0;i < readers.size();++i)
            if(readers[i]->valid)
                heap.push(i);

        tree.bulk_load_empty([&](std::byte* key_out,rid& rid_out) -> bool
        {
            if(heap.empty())
                return false;
            const std::size_t best = heap.top();
            heap.pop();
            const std::byte* src = readers[best]->head.data();
            std::memcpy(key_out,src,key_size);
            rid_out.pid = read_u64(src + key_size);
            rid_out.sid = read_u32(src + key_size + 8);
            readers[best]->advance(stride);
            if(readers[best]->valid)
                heap.push(best);
            return true;
        });

        readers.clear();
        cleanup_runs();
    }
};

} // namespace

import_service::import_service(database_manager& catalog) noexcept : catalog_(catalog) {}

std::uint64_t import_service::load(const import_request& request,statement_context& ctx)
{
    ctx.set_state(statement_phase::preparing,0,std::nullopt,std::nullopt);
    if(request.delimiter == '\0' || request.delimiter == '\n' || request.delimiter == '\r')
        throw db_error(error_code::feature_unsupported,"unsupported import delimiter");
    if(request.input.empty() || request.input.native().find('\0') != std::string::npos)
        throw db_error(error_code::invalid_argument,"invalid import file path");

    table_lease table = catalog_.open_table(request.table);
    const table_schema& schema = table.schema();

    if(!std::filesystem::exists(request.input))
        throw db_error(error_code::object_not_found,"import input file does not exist");
    if(!std::filesystem::is_regular_file(request.input))
        throw db_error(error_code::invalid_argument,"import input path is not a regular file");

    std::ifstream input(request.input,std::ios::binary);
    if(!input)
    {
        error_context ec;
        ec.operation = "import.open";
        ec.path = request.input.string();
        ec.os_error = errno;
        throw db_error(error_code::io_error,"failed to open import file",std::move(ec));
    }
    std::vector<char> io_buffer(64 * 1024);
    input.rdbuf()->pubsetbuf(io_buffer.data(),static_cast<std::streamsize>(io_buffer.size()));

    ctx.input_path = request.input.string();

    std::vector<bool> col_nullable(schema.columns.size(),true);
    for(std::size_t i = 0;i < schema.columns.size();++i)
        col_nullable[i] = column_nullable(schema,schema.columns[i]);

    auto parse_csv_line = [&](const std::string& line,row& out_row)
    {
        const std::size_t col_count = schema.columns.size();
        std::size_t col_idx = 0;
        std::size_t start = 0;
        const std::size_t len = line.size();

        while(true)
        {
            std::size_t delim_pos = line.find(request.delimiter,start);
            std::size_t end = (delim_pos == std::string::npos) ? len : delim_pos;
            if(col_idx >= col_count)
                throw db_error(error_code::invalid_argument,"too many columns in import row");

            std::string_view field(line.data() + start,end - start);
            const column_schema& col = schema.columns[col_idx];
            if(field == "\\N")
            {
                if(!col_nullable[col_idx])
                    throw db_error(error_code::not_null_violation,"NULL in non-nullable import column");
                out_row[col_idx] = std::monostate{};
            }
            else
            {
                switch(col.type)
                {
                    case data_type::INT:
                        out_row[col_idx] = parse_import_int(field);
                        break;
                    case data_type::FLOAT:
                        out_row[col_idx] = parse_import_float(field);
                        break;
                    case data_type::VARCHAR:
                        if(field.size() > col.max_length)
                            throw db_error(error_code::value_out_of_range,"import string exceeds column width");
                        if(auto* existing = std::get_if<std::string>(&out_row[col_idx]))
                            existing->assign(field.data(),field.size());
                        else
                            out_row[col_idx] = std::string(field);
                        break;
                    case data_type::DATE:
                    {
                        std::optional<date_value> d = parse_date(field);
                        if(!d)
                            throw db_error(error_code::value_out_of_range,"invalid DATE field in import");
                        out_row[col_idx] = *d;
                        break;
                    }
                }
            }
            ++col_idx;
            if(delim_pos == std::string::npos)
                break;
            start = delim_pos + 1;
        }

        if(col_idx != col_count)
            throw db_error(error_code::invalid_argument,"too few columns in import row");
    };

    // Determine whether we can use the fast empty-table bulk loading path.
    bool can_bulk_load = (table.records().record_count() == 0);
    std::vector<const index_schema*> ready_indexes;
    for(const index_schema& idx : schema.indexes)
    {
        if(idx.state != index_state::ready)
            continue;
        ready_indexes.push_back(&idx);
        if(can_bulk_load && table.index(idx.id).entry_count() != 0)
            can_bulk_load = false;
    }
    if(ready_indexes.empty())
        can_bulk_load = false;
    if(schema.primary_key)
    {
        bool pk_found = false;
        for(const index_schema* idx : ready_indexes)
            if(idx->id == schema.primary_key->index)
                pk_found = true;
        if(!pk_found)
            can_bulk_load = false;
    }
    for(const foreign_key_schema& fk : schema.foreign_keys)
    {
        if(fk.parent_table == schema.id)
        {
            can_bulk_load = false; // Self-referencing FK uses incremental path.
            break;
        }
    }

    mutation_service mutations(&catalog_);
    std::string line;
    std::size_t line_number = 0;
    row parsed_row(schema.columns.size());

    if(can_bulk_load)
    {
        // Build outgoing FK parent checkers (preload small/medium 1-INT and 2-INT parent PKs).
        std::vector<fk_parent_checker> fk_checkers;
        fk_checkers.reserve(schema.foreign_keys.size());
        std::size_t fk_mem_budget = 12 * 1024 * 1024;
        for(const foreign_key_schema& fk : schema.foreign_keys)
        {
            fk_parent_checker checker;
            checker.child_ordinals = resolve_index_ordinals(schema,fk.child_columns);
            checker.parent_lease.emplace(catalog_.open_table(fk.parent_table));
            const table_schema& parent_schema = checker.parent_lease->schema();
            if(!parent_schema.primary_key)
                throw db_error(error_code::invalid_format,"foreign key parent missing primary key");
            checker.parent_pk_index = parent_schema.primary_key->index;
            const bplus_tree& ptree = checker.parent_lease->index(checker.parent_pk_index);
            const auto& pcols = ptree.codec().columns();
            const std::uint64_t pcount = ptree.entry_count();
            if(pcols.size() == 1 && pcols[0].type == data_type::INT &&
               pcount <= fk_mem_budget / sizeof(std::int32_t))
            {
                checker.mode = fk_parent_checker::lookup_mode::int1_vec;
                checker.int1_keys.reserve(static_cast<std::size_t>(pcount));
                const std::size_t off0 = (pcols.size() + 7u) / 8u;
                ptree.for_each_raw_key([&](const std::byte* raw,std::uint32_t)
                {
                    checker.int1_keys.push_back(static_cast<std::int32_t>(read_u32(raw + off0)));
                });
                fk_mem_budget -= checker.int1_keys.size() * sizeof(std::int32_t);
            }
            else if(pcols.size() == 2 && pcols[0].type == data_type::INT && pcols[1].type == data_type::INT &&
                    pcount <= fk_mem_budget / sizeof(std::uint64_t))
            {
                checker.mode = fk_parent_checker::lookup_mode::int2_vec;
                checker.int2_keys.reserve(static_cast<std::size_t>(pcount));
                const std::size_t off0 = (pcols.size() + 7u) / 8u;
                const std::size_t off1 = off0 + 4;
                ptree.for_each_raw_key([&](const std::byte* raw,std::uint32_t)
                {
                    const auto a = static_cast<std::int32_t>(read_u32(raw + off0));
                    const auto b = static_cast<std::int32_t>(read_u32(raw + off1));
                    checker.int2_keys.push_back(pack_int2_key(a,b));
                });
                fk_mem_budget -= checker.int2_keys.size() * sizeof(std::uint64_t);
            }
            fk_checkers.push_back(std::move(checker));
        }

        // Build per-index raw-key bulk collectors within a strict 12 MB combined RAM budget.
        std::vector<bulk_index_collector> collectors(ready_indexes.size());
        std::optional<std::size_t> pk_collector_pos;
        const std::size_t per_idx_budget = std::max<std::size_t>(
            2 * 1024 * 1024,
            (12 * 1024 * 1024) / std::max<std::size_t>(1,ready_indexes.size()));

        std::size_t max_key_size = 0;
        for(std::size_t i = 0;i < ready_indexes.size();++i)
        {
            const index_schema* idx = ready_indexes[i];
            auto& col = collectors[i];
            col.id = idx->id;
            col.origin = idx->origin;
            col.ordinals = resolve_index_ordinals(schema,idx->columns);
            col.cols = table.index(idx->id).codec().columns();
            col.offsets = compute_key_col_offsets(col.cols);
            col.key_size = table.index(idx->id).key_size();
            col.stride = static_cast<std::size_t>(col.key_size) + 12u;
            col.run_budget_bytes = per_idx_budget;
            max_key_size = std::max<std::size_t>(max_key_size,col.key_size);
            if(schema.primary_key && schema.primary_key->index == idx->id)
                pk_collector_pos = i;
        }

        std::vector<std::vector<std::byte>> row_keys(collectors.size());
        std::vector<bool> row_key_present(collectors.size(),false);
        for(std::size_t i = 0;i < collectors.size();++i)
            row_keys[i].resize(collectors[i].key_size);

        record_file& records_ = table.records();
        const row_codec& codec_ = table.codec();
        std::uint64_t bulk_rows = 0;
        bool bulk_active = true;

        auto flush_bulk_indexes = [&]()
        {
            if(bulk_rows == 0)
            {
                for(auto& c : collectors)
                    c.cleanup_runs();
                return;
            }
            // Free parent FK memory before building/merging indexes to minimize peak RSS.
            fk_checkers.clear();
            const statement_phase saved_phase = ctx.phase;
            ctx.phase = statement_phase::applying_row;
            for(auto& c : collectors)
                c.finish_into_tree(table.index(c.id));
            ctx.completed_rows = bulk_rows;
            ctx.phase = saved_phase;
        };

        while(bulk_active && std::getline(input,line))
        {
            ++line_number;
            ctx.input_line = line_number;
            ctx.phase = statement_phase::preparing;

            if(!line.empty() && line.back() == '\r')
                line.pop_back();

            try
            {
                parse_csv_line(line,parsed_row);

                // Validate row encoding first (exact same check order as mutation_service::insert).
                record_bytes encoded_row = codec_.encode(parsed_row);
                if(bulk_rows == std::numeric_limits<std::uint64_t>::max())
                    throw db_error(error_code::resource_limit,"completed row count exhausted");

                // Encode index keys & check PK NOT NULL + monotonic uniqueness.
                bool need_fallback = false;
                for(std::size_t i = 0;i < collectors.size();++i)
                {
                    row_key_present[i] = encode_raw_index_key(
                        parsed_row,collectors[i].ordinals,collectors[i].cols,
                        collectors[i].offsets,collectors[i].key_size,row_keys[i].data());
                    if(pk_collector_pos && i == *pk_collector_pos && !row_key_present[i])
                        throw db_error(error_code::not_null_violation,"primary key column cannot be NULL");
                    if(row_key_present[i] &&
                       (collectors[i].origin == index_origin::primary_key ||
                        collectors[i].origin == index_origin::unique))
                    {
                        if(!collectors[i].check_monotonic_unique(row_keys[i].data()))
                            need_fallback = true;
                    }
                }

                if(need_fallback)
                {
                    // Out-of-order or duplicate PK/UNIQUE: commit all prior rows cleanly into
                    // the B+ trees, then process this row and the remainder incrementally.
                    flush_bulk_indexes();
                    bulk_active = false;
                    ctx.phase = statement_phase::preparing;
                    (void)mutations.insert(table,parsed_row,ctx);
                    break;
                }

                // Check outgoing FKs against fast sorted parent key vectors.
                for(auto& fk : fk_checkers)
                {
                    if(!fk.check(parsed_row))
                        throw db_error(error_code::foreign_key_violation,"foreign key parent row does not exist");
                }

                // Commit row into heap & stage index entries.
                ctx.phase = statement_phase::applying_row;
                const rid id_val = records_.insert(encoded_row);
                for(std::size_t i = 0;i < collectors.size();++i)
                {
                    if(!row_key_present[i])
                        continue;
                    if(collectors[i].origin == index_origin::primary_key ||
                       collectors[i].origin == index_origin::unique)
                        collectors[i].record_unique_key(row_keys[i].data());
                    collectors[i].append(row_keys[i].data(),id_val);
                }
                ++bulk_rows;
                ctx.phase = statement_phase::between_rows;
            }
            catch(...)
            {
                if(bulk_active && bulk_rows > 0)
                {
                    // Ensure all previously written heap rows have consistent indexes before propagating error.
                    const statement_phase err_phase = ctx.phase;
                    flush_bulk_indexes();
                    ctx.phase = (err_phase == statement_phase::applying_row)
                        ? statement_phase::applying_row
                        : statement_phase::preparing;
                }
                throw;
            }
        }

        if(bulk_active)
        {
            flush_bulk_indexes();
            ctx.phase = statement_phase::between_rows;
            if(input.bad())
            {
                error_context ec;
                ec.operation = "import.read";
                ec.path = request.input.string();
                ec.os_error = errno;
                throw db_error(error_code::io_error,"failed while reading import file",std::move(ec));
            }
            return ctx.completed_rows;
        }
    }

    // Incremental path (non-empty table, self-referencing FK, no indexes, or post-fallback):
    // mutation_service lazily enables per-index Blocked Bloom Filters for negative duplicate checks.
    while(std::getline(input,line))
    {
        ++line_number;
        ctx.input_line = line_number;
        ctx.phase = statement_phase::preparing;

        if(!line.empty() && line.back() == '\r')
            line.pop_back();

        parse_csv_line(line,parsed_row);
        (void)mutations.insert(table,parsed_row,ctx);
    }

    if(input.bad())
    {
        error_context ec;
        ec.operation = "import.read";
        ec.path = request.input.string();
        ec.os_error = errno;
        throw db_error(error_code::io_error,"failed while reading import file",std::move(ec));
    }

    return ctx.completed_rows;
}




/*
    CLASS : ENGINE
    docs:
        Own options and, once implemented, the data-root lock and storage/catalog stack.
        Normal construction loads an existing root; initialize is a separate action.
        Construct into ready only after all startup checks and resources succeed.
        Never report success for an unsupported AST or empty implementation.

    methods:
        initialize   : Validate root/ownership, lock it, initialize or reset only owned
                       data. Preserve unrelated files; never recursively delete the root.
        use_database : Resolve CLI -d just like USE, keeping catalog as session owner.
        execute_sql  : Create one ctx, parse/bind/execute/seal, return an owned outcome.
                       Before UPDATE/DELETE, finish collecting RID targets and close scan.
                       Convert errors using code AND phase; preserve completed prefixes
                       and metadata_published. Poison on unknown writes or fatal errors.
        state        : Inspect ready/poisoned/closed without I/O.
        shutdown     : Release results/scans/leases, close through database_manager/BPM,
                       release lock, then become closed. Explicitly report close failures.

    implementation:
        Startup locking, initialization/reset, statement dispatch and shutdown are implemented.
        Fixed query assembly supports single-table predicates, correlated subqueries and LIMIT.
        Join/aggregate/sort, index/constraint changes and import report feature_unsupported.
        Formatter and CLI integration remain separate work.
*/































namespace
{

db_error engine_io(const std::string& operation,const std::filesystem::path& path,int number)
{
    error_context context;
    context.operation = operation;
    context.path = path.string();
    context.os_error = number;
    return db_error(error_code::io_error,"engine filesystem operation failed",std::move(context));
}

std::filesystem::path engine_root(const engine_options& options,bool initializing)
{
    if(options.data_root.empty() || options.data_root.native().find('\0') != std::string::npos ||
       options.buffer_frames < 2 || options.buffer_frames >= std::numeric_limits<frame_id>::max())
        throw db_error(error_code::invalid_argument,"invalid engine options");
    std::filesystem::path root = std::filesystem::weakly_canonical(std::filesystem::absolute(options.data_root));
    if(initializing)
    {
        const char * home = std::getenv("HOME");
        std::filesystem::path project = std::filesystem::weakly_canonical(
            std::filesystem::path(__FILE__).parent_path().parent_path().parent_path());
        if(root == root.root_path() || root == std::filesystem::current_path() || root == project ||
           (home && root == std::filesystem::weakly_canonical(home)))
            throw db_error(error_code::invalid_argument,"unsafe initialization directory");
        std::filesystem::create_directories(root);
    }
    if(!std::filesystem::exists(root))
        throw db_error(error_code::object_not_found,"data directory does not exist");
    if(!std::filesystem::is_directory(root))
        throw db_error(error_code::invalid_argument,"data root is not a directory");
    return root;
}

int acquire_engine_lock(const std::filesystem::path& root)
{
    std::filesystem::path file = root / ".idbs.lock";
    fd_guard descriptor(::open(file.c_str(),O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,0600));
    if(descriptor.get() < 0)
        throw engine_io("engine.lock.open",file,errno);
    struct stat status{};
    if(::fstat(descriptor.get(),&status) != 0)
        throw engine_io("engine.lock.stat",file,errno);
    if(!S_ISREG(status.st_mode))
        throw db_error(error_code::invalid_argument,"engine lock must be a regular file");
    if(::flock(descriptor.get(),LOCK_EX | LOCK_NB) != 0)
    {
        int number = errno;
        if(number == EWOULDBLOCK || number == EAGAIN)
            throw db_error(error_code::resource_busy,"data directory is already in use");
        throw engine_io("engine.lock.acquire",file,number);
    }
    // Keep the lock file in place: unlinking it would allow locking a second inode.
    return descriptor.release();
}

void close_engine_lock(fd_guard& lock,const std::filesystem::path& root)
{
    int descriptor = lock.release();
    if(descriptor >= 0 && ::close(descriptor) != 0)
        throw engine_io("engine.lock.close",root / ".idbs.lock",errno);
}

bool recoverable_engine_error(error_code code)
{
    switch(code)
    {
        case error_code::invalid_argument:
        case error_code::syntax_error:
        case error_code::feature_unsupported:
        case error_code::no_database:
        case error_code::object_not_found:
        case error_code::object_exists:
        case error_code::ambiguous_column:
        case error_code::type_mismatch:
        case error_code::value_out_of_range:
        case error_code::not_null_violation:
        case error_code::duplicate_key:
        case error_code::foreign_key_violation:
        case error_code::primary_key_definition:
        case error_code::dependency_exists:
        case error_code::buffer_exhausted:
        case error_code::resource_busy:
        case error_code::resource_limit:
            return true;
        default:
            return false;
    }
}

void select_database(database_manager& catalog,std::string_view name)
{
    for(const database_info& database : catalog.list_databases())
        if(database.name == name)
        {
            catalog.use_database(database.id);
            return;
        }
    throw db_error(error_code::object_not_found,"database does not exist");
}

class execution_dispatch
{
private:
    database_manager& catalog_;
    const engine_options& options_;
    statement_context& context_;

    statement_result names_result(const std::string& label,const std::vector<std::string>& names)
    {
        result_schema columns{{label,data_type::VARCHAR,false}};
        result_spool rows(columns,options_.result_buffer);
        for(const std::string& name : names)
            rows.append({name});
        rows.seal();
        return query_result{std::move(columns),std::move(rows)};
    }
public:
    execution_dispatch(database_manager& catalog,const engine_options& options,statement_context& context)
        : catalog_(catalog),options_(options),context_(context) {}

    statement_result operator()(const bound_create_database& statement)
    {
        (void)catalog_.create_database(statement.name,context_);
        return command_result{};
    }
    statement_result operator()(const bound_drop_database& statement)
    {
        catalog_.drop_database(statement.id,context_);
        return command_result{};
    }
    statement_result operator()(const bound_use_database& statement)
    {
        catalog_.use_database(statement.id);
        return command_result{};
    }
    statement_result operator()(const bound_show_databases&)
    {
        std::vector<std::string> names;
        for(const database_info& database : catalog_.list_databases())
            names.push_back(database.name);
        return names_result("DATABASES",names);
    }
    statement_result operator()(const bound_show_tables&)
    {
        std::vector<std::string> names;
        for(const table_info& table : catalog_.list_tables())
            names.push_back(table.name);
        return names_result("TABLES",names);
    }
    statement_result operator()(const bound_show_indexes& statement)
    {
        std::vector<std::string> names;
        for(const bound_table& table : statement.tables)
            for(const index_schema& index : table.schema.indexes)
                names.push_back(table.schema.name + "." + index.name);
        std::sort(names.begin(),names.end());
        return names_result("INDEXES",names);
    }
    statement_result operator()(const bound_create_table& statement)
    {
        (void)catalog_.create_table(statement.request,context_);
        return command_result{};
    }
    statement_result operator()(const bound_drop_table& statement)
    {
        catalog_.drop_table(statement.table.schema.id,context_);
        return command_result{};
    }
    statement_result operator()(const bound_describe_table& statement)
    {
        describe_result result{statement.table.schema,{}};

        for(const foreign_key_schema& key : result.table.foreign_keys)
        {
            if(key.parent_table == result.table.id)
                continue;

            bool present = false;
            for(const table_schema& parent : result.referenced_tables)
                if(parent.id == key.parent_table)
                    present = true;

            if(!present)
                result.referenced_tables.push_back(catalog_.describe_table(key.parent_table));
        }

        return result;
    }
    statement_result operator()(const bound_noop&) { return command_result{}; }
    statement_result operator()(bound_select&& statement)
    {
        result_schema expected_columns = statement.columns;
        query_plan logical = planner{}.build(std::move(statement),options_.planning);
        physical_plan physical = optimizer{}.optimize(std::move(logical),options_.optimization,options_.planning);
        std::unique_ptr<executor> pipeline = make_graph_executor(
            physical,catalog_,options_.result_buffer.memory_limit_bytes,options_.data_root / ".idbs_tmp");
        result_spool rows(pipeline->schema(),options_.result_buffer);
        pipeline->open();
        while(std::optional<row> input = pipeline->next())
            rows.append(*input);
        pipeline->close();
        rows.seal();
        return query_result{std::move(expected_columns),std::move(rows)};
    }
    statement_result operator()(const bound_insert& statement)
    {
        table_lease table = catalog_.open_table(statement.table.schema.id);
        mutation_service mutations(&catalog_);
        for(const row& values : statement.rows)
            (void)mutations.insert(table,values,context_);
        return affected_rows_result{context_.completed_rows};
    }
    statement_result operator()(bound_update&& statement)
    {
        table_lease table = catalog_.open_table(statement.table.schema.id);
        rid_spool targets = collect_targets_with_plan(
            table,statement.table,std::move(statement.where),catalog_,options_);
        mutation_service mutations(&catalog_);
        while(std::optional<rid> id = targets.next())
        {
            context_.phase = statement_phase::preparing;
            row replacement = table.codec().decode(table.records().get(*id));
            for(const bound_assignment& assignment : statement.assignments)
                replacement[assignment.column.ordinal] = assignment.replacement;
            (void)mutations.update(table,*id,replacement,context_);
        }
        targets.finalize();
        return affected_rows_result{context_.completed_rows};
    }
    statement_result operator()(bound_delete&& statement)
    {
        table_lease table = catalog_.open_table(statement.table.schema.id);
        rid_spool targets = collect_targets_with_plan(
            table,statement.table,std::move(statement.where),catalog_,options_);
        mutation_service mutations(&catalog_);
        while(std::optional<rid> id = targets.next())
            (void)mutations.erase(table,*id,context_);
        targets.finalize();
        return affected_rows_result{context_.completed_rows};
    }
    statement_result operator()(const bound_add_index& statement)
    {
        std::vector<column_id> col_ids;
        col_ids.reserve(statement.definition.columns.size());
        for(std::size_t ord : statement.definition.columns)
            col_ids.push_back(statement.table.schema.columns[ord].id);
        ddl_service ddl(catalog_);
        (void)ddl.create_index({statement.table.schema.id,std::move(col_ids),
                                statement.definition.name,false},context_);
        return command_result{};
    }
    statement_result operator()(const bound_add_unique& statement)
    {
        std::vector<column_id> col_ids;
        col_ids.reserve(statement.definition.columns.size());
        for(std::size_t ord : statement.definition.columns)
            col_ids.push_back(statement.table.schema.columns[ord].id);
        ddl_service ddl(catalog_);
        (void)ddl.create_index({statement.table.schema.id,std::move(col_ids),
                                statement.definition.name,true},context_);
        return command_result{};
    }
    statement_result operator()(const bound_drop_index& statement)
    {
        ddl_service ddl(catalog_);
        ddl.drop_index(statement.table.schema.id,statement.id,context_);
        return command_result{};
    }
    statement_result operator()(const bound_add_primary_key& statement)
    {
        std::vector<column_id> col_ids;
        col_ids.reserve(statement.definition.columns.size());
        for(std::size_t ord : statement.definition.columns)
            col_ids.push_back(statement.table.schema.columns[ord].id);
        ddl_service ddl(catalog_);
        (void)ddl.add_primary_key({statement.table.schema.id,std::move(col_ids),
                                   statement.definition.name},context_);
        return command_result{};
    }
    statement_result operator()(const bound_drop_primary_key& statement)
    {
        ddl_service ddl(catalog_);
        ddl.drop_primary_key(statement.table.schema.id,std::nullopt,context_);
        return command_result{};
    }
    statement_result operator()(const bound_add_foreign_key& statement)
    {
        const table_schema& child_schema = statement.table.schema;
        const table_schema& parent_schema = statement.definition.references_self
            ? child_schema
            : statement.definition.parent_table->schema;
        std::vector<column_id> child_ids;
        child_ids.reserve(statement.definition.child_columns.size());
        for(std::size_t ord : statement.definition.child_columns)
            child_ids.push_back(child_schema.columns[ord].id);
        std::vector<column_id> parent_ids;
        parent_ids.reserve(statement.definition.parent_columns.size());
        for(std::size_t ord : statement.definition.parent_columns)
            parent_ids.push_back(parent_schema.columns[ord].id);
        ddl_service ddl(catalog_);
        (void)ddl.add_foreign_key({child_schema.id,std::move(child_ids),
                                   parent_schema.id,std::move(parent_ids),
                                   statement.definition.name},context_);
        return command_result{};
    }
    statement_result operator()(const bound_drop_foreign_key& statement)
    {
        ddl_service ddl(catalog_);
        ddl.drop_foreign_key(statement.table.schema.id,statement.id,context_);
        return command_result{};
    }
    statement_result operator()(const bound_load& statement)
    {
        if(statement.delimiter.size() != 1)
            throw db_error(error_code::feature_unsupported,"only single-character import delimiters are supported");
        import_service importer(catalog_);
        std::uint64_t count = importer.load(
            {statement.table.schema.id,statement.input_path,statement.delimiter[0]},context_);
        return affected_rows_result{count};
    }
    template<class Statement>
    statement_result operator()(const Statement&)
    {
        throw db_error(error_code::feature_unsupported,"this statement has no execution service yet");
    }
};

} // namespace

struct engine::runtime
{
    // Destruction reverses this order; keep the directory locked until all
    // catalog registrations, buffer frames and file handles are released.
    fd_guard lock;
    catalog_store store;
    file_manager files;
    buffer_pool_manager buffers;
    database_manager catalog;

    explicit runtime(const engine_options& options)
        : lock(acquire_engine_lock(options.data_root)),
          store(options.data_root),
          buffers(files,options.buffer_frames),
          catalog(store,files,buffers) {}
};

engine::engine(engine_options options):options_(std::move(options))
{
    options_.data_root = engine_root(options_,false);
    runtime_ = std::make_unique<runtime>(options_);
    state_ = engine_state::ready;
}

engine::~engine() noexcept
{
    try
    {
        shutdown();
    }
    catch(...)
    {
        std::fprintf(stderr,"[WARN] Failed to shut down database engine.\n");
        runtime_.reset();
    }
}

void engine::initialize(const engine_options& options)
{
    std::filesystem::path root = engine_root(options,true);
    fd_guard lock(acquire_engine_lock(root));
    catalog_store store(root);
    if(!std::filesystem::exists(root / "engine.meta.json"))
    {
        for(const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(root))
            if(entry.path().filename() != ".idbs.lock")
                throw db_error(error_code::invalid_argument,"cannot initialize an unowned nonempty directory");
        store.init_meta();
    }
    else
    {
        root_catalog snapshot = store.load_root();
        // Validate every database before changing any published catalog.
        for(const database_info& database : snapshot.databases)
            (void)store.load_database(database.id);
        file_manager files;
        buffer_pool_manager buffers(files,options.buffer_frames);
        database_manager catalog(store,files,buffers);
        for(const database_info& database : snapshot.databases)
        {
            statement_context context;
            catalog.drop_database(database.id,context);
        }
        catalog.close();
        buffers.shutdown();
        std::error_code tmp_ec;
        std::filesystem::remove_all(root / ".idbs_tmp",tmp_ec);
    }
    close_engine_lock(lock,root);
}

void engine::use_database(std::string_view name)
{
    if(state_ != engine_state::ready)
        throw db_error(error_code::resource_busy,"engine is not ready");
    try
    {
        select_database(runtime_->catalog,name);
    }
    catch(const db_error& error)
    {
        if(!recoverable_engine_error(error.code()))
            state_ = engine_state::poisoned;
        throw;
    }
    catch(...)
    {
        state_ = engine_state::poisoned;
        throw;
    }
}

statement_outcome engine::execute_sql(std::string_view sql)
{
    statement_context context;
    try
    {
        if(state_ != engine_state::ready)
        {
            failure_info failure;
            failure.code = error_code::resource_busy;
            failure.message = "engine is not ready";
            failure.effect = state_ == engine_state::closed ? failure_effect::unchanged : failure_effect::unknown;
            failure.fatal = true;
            return failure;
        }
        try
        {
            node_ptr<statement> ast = parser{}.parse_one(sql);
            bound_statement bound = binder{}.bind(*ast,runtime_->catalog);
            return std::visit(execution_dispatch(runtime_->catalog,options_,context),std::move(bound));
        }
        catch(const db_error& error)
        {
            bool writing = context.phase == statement_phase::applying_row;
            bool published = context.phase == statement_phase::metadata_published;
            bool fatal = writing || published || !recoverable_engine_error(error.code());
            if(fatal)
                state_ = engine_state::poisoned;
            failure_info failure;
            failure.code = error.code();
            failure.message = error.what();
            failure.context = error.context();
            failure.completed_rows = context.completed_rows;
            failure.input_path = context.input_path;
            failure.input_line = context.input_line;
            failure.fatal = fatal;
            failure.effect = published ? failure_effect::metadata_published :
                fatal ? failure_effect::unknown :
                context.completed_rows != 0 ? failure_effect::completed_prefix : failure_effect::unchanged;
            return failure;
        }
        catch(const std::filesystem::filesystem_error& error)
        {
            state_ = engine_state::poisoned;
            failure_info failure;
            failure.code = error_code::io_error;
            failure.message = error.what();
            failure.context.path = error.path1().string();
            failure.context.os_error = error.code().value();
            failure.completed_rows = context.completed_rows;
            failure.effect = context.phase == statement_phase::metadata_published ?
                failure_effect::metadata_published : failure_effect::unknown;
            return failure;
        }
    }
    catch(...)
    {
        // Includes allocation failures while constructing either result variant.
        state_ = engine_state::poisoned;
        throw;
    }
}

statement_outcome engine::import_file(const import_request& request)
{
    statement_context context;
    try
    {
        if(state_ != engine_state::ready)
        {
            failure_info failure;
            failure.code = error_code::resource_busy;
            failure.message = "engine is not ready";
            failure.effect = state_ == engine_state::closed ? failure_effect::unchanged : failure_effect::unknown;
            failure.fatal = true;
            return failure;
        }
        try
        {
            import_service importer(runtime_->catalog);
            std::uint64_t rows = importer.load(request,context);
            return statement_result{affected_rows_result{rows}};
        }
        catch(const db_error& error)
        {
            bool writing = context.phase == statement_phase::applying_row;
            bool published = context.phase == statement_phase::metadata_published;
            bool fatal = writing || published || !recoverable_engine_error(error.code());
            if(fatal)
                state_ = engine_state::poisoned;
            failure_info failure;
            failure.code = error.code();
            failure.message = error.what();
            failure.context = error.context();
            failure.completed_rows = context.completed_rows;
            failure.input_path = context.input_path;
            failure.input_line = context.input_line;
            failure.fatal = fatal;
            failure.effect = published ? failure_effect::metadata_published :
                fatal ? failure_effect::unknown :
                context.completed_rows != 0 ? failure_effect::completed_prefix : failure_effect::unchanged;
            return failure;
        }
        catch(const std::filesystem::filesystem_error& error)
        {
            state_ = engine_state::poisoned;
            failure_info failure;
            failure.code = error_code::io_error;
            failure.message = error.what();
            failure.context.path = error.path1().string();
            failure.context.os_error = error.code().value();
            failure.completed_rows = context.completed_rows;
            failure.input_path = context.input_path;
            failure.input_line = context.input_line;
            failure.effect = failure_effect::unknown;
            return failure;
        }
    }
    catch(...)
    {
        state_ = engine_state::poisoned;
        throw;
    }
}

statement_outcome engine::import_file(std::string_view table_name,
                                      const std::filesystem::path& input_path,
                                      char delimiter)
{
    statement_context context;
    try
    {
        if(state_ != engine_state::ready)
        {
            failure_info failure;
            failure.code = error_code::resource_busy;
            failure.message = "engine is not ready";
            failure.effect = state_ == engine_state::closed ? failure_effect::unchanged : failure_effect::unknown;
            failure.fatal = true;
            return failure;
        }
        try
        {
            table_id tid = invalid_table_id;
            for(const table_info& info : runtime_->catalog.list_tables())
                if(info.name == table_name)
                {
                    tid = info.id;
                    break;
                }
            if(tid == invalid_table_id)
                throw db_error(error_code::object_not_found,"import target table does not exist");
            return import_file(import_request{tid,input_path,delimiter});
        }
        catch(const db_error& error)
        {
            bool fatal = !recoverable_engine_error(error.code());
            if(fatal)
                state_ = engine_state::poisoned;
            failure_info failure;
            failure.code = error.code();
            failure.message = error.what();
            failure.context = error.context();
            failure.effect = fatal ? failure_effect::unknown : failure_effect::unchanged;
            failure.fatal = fatal;
            return failure;
        }
    }
    catch(...)
    {
        state_ = engine_state::poisoned;
        throw;
    }
}

engine_state engine::state() const noexcept
{
    return state_;
}

void engine::shutdown()
{
    if(state_ == engine_state::closed || !runtime_)
    {
        state_ = engine_state::closed;
        return;
    }
    try
    {
        runtime_->catalog.close();
        runtime_->buffers.shutdown();
        close_engine_lock(runtime_->lock,options_.data_root);
        runtime_.reset();
        state_ = engine_state::closed;
    }
    catch(...)
    {
        state_ = engine_state::poisoned;
        throw;
    }
}

/*
    FUNCTIONS : WRITE BATCH / WRITE INTERACTIVE
    docs:
        Borrow output and consume a prepared outcome once; never query/mutate storage.
        Batch commands print @; mutations print rows/count/@; queries always print a
        header even when empty. FLOAT displays two decimals; NULL is a separate token.
        Map errors to fixed messages by code; raw context belongs on stderr.
        Finalize result staging before @, flush each block, and check stream state.
        Handle both throwing streams and badbit/failbit without exceptions.
        Output failures escape to CLI and cause nonzero exit; do not append another
        error block or imply rollback after a DML result was already committed.
        Interactive display uses the same outcome, with no batch-mode prompt leakage.
        Batch CSV and interactive tables share checked writes and consume owned results.
*/

namespace
{

class output_writer
{
private:
    std::ostream& output_;
    std::ios_base::fmtflags flags_;
    std::ostream * tied_;
    std::string operation_;

    db_error failure() const
    {
        error_context context;
        context.operation = operation_;

        return db_error(error_code::io_error,"result output failed",std::move(context));
    }

public:
    output_writer(std::ostream& output,bool interactive)
        : output_(output),flags_(output.flags()),tied_(output.tie()),
          operation_(interactive ? "write_interactive" : "write_batch")
    {
        if(!output_.good() || !output_.rdbuf())
            throw failure();

        output_.unsetf(std::ios_base::unitbuf);
        output_.tie(nullptr);
    }

    ~output_writer() noexcept
    {
        output_.flags(flags_);
        output_.tie(tied_);
    }

    void write(std::string_view text)
    {
        while(!text.empty())
        {
            std::size_t count = std::min(text.size(),
                static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()));

            try
            {
                output_.write(text.data(),static_cast<std::streamsize>(count));
            }
            catch(...)
            {
                throw failure();
            }

            if(!output_)
                throw failure();

            text.remove_prefix(count);
        }
    }

    void flush()
    {
        try
        {
            output_.flush();
        }
        catch(...)
        {
            throw failure();
        }

        if(!output_)
            throw failure();
    }
};


class output_cleanup
{
private:
    query_result * query_ = nullptr;

public:
    explicit output_cleanup(statement_outcome& outcome)
    {
        if(statement_result * result = std::get_if<statement_result>(&outcome))
            query_ = std::get_if<query_result>(result);
    }

    ~output_cleanup() noexcept
    {
        if(!query_)
            return;

        try
        {
            query_->rows.finalize();
        }
        catch(...)
        {
            // Normal cleanup is explicit; preserve the original output/read error.
        }
    }
};


const char * output_message(error_code code) noexcept
{
    switch(code)
    {
        case error_code::invalid_argument: return "invalid argument";
        case error_code::syntax_error: return "syntax error";
        case error_code::feature_unsupported: return "feature unsupported";
        case error_code::no_database: return "no database selected";
        case error_code::object_not_found: return "object not found";
        case error_code::object_exists: return "object already exists";
        case error_code::ambiguous_column: return "ambiguous column";
        case error_code::type_mismatch: return "type mismatch";
        case error_code::value_out_of_range: return "value out of range";
        case error_code::not_null_violation: return "null value is not allowed";
        case error_code::invalid_rid: return "invalid record identifier";
        case error_code::record_not_found: return "record not found";
        case error_code::duplicate_key: return "duplicate key";
        case error_code::foreign_key_violation: return "foreign constraint violation";
        case error_code::primary_key_definition: return "primary constraint definition invalid";
        case error_code::dependency_exists: return "foreign constraint dependency";
        case error_code::invalid_file_handle: return "invalid file handle";
        case error_code::invalid_page: return "invalid storage page";
        case error_code::invalid_format: return "invalid storage format";
        case error_code::io_error: return "storage I/O failure";
        case error_code::buffer_exhausted: return "buffer pool exhausted";
        case error_code::resource_busy: return "resource busy";
        case error_code::resource_limit: return "resource limit exceeded";
        case error_code::internal_error: return "internal execution failure";
    }

    return "internal execution failure";
}


struct output_cell
{
    std::string text;
    bool string_value = false;
};


output_cell format_value(const value& input)
{
    if(std::holds_alternative<std::monostate>(input))
        return {"NULL",false};

    if(const std::int32_t * number = std::get_if<std::int32_t>(&input))
        return {std::to_string(*number),false};

    if(const double * number = std::get_if<double>(&input))
    {
        if(!std::isfinite(*number))
            throw db_error(error_code::internal_error,"non-finite output value");

        std::ostringstream text;
        text.imbue(std::locale::classic());
        text.exceptions(std::ios_base::badbit | std::ios_base::failbit);
        text << std::fixed << std::setprecision(2) << *number;

        return {text.str(),false};
    }

    if(const std::string * text = std::get_if<std::string>(&input))
        return {*text,true};

    if(const date_value * d = std::get_if<date_value>(&input))
    {
        if(!is_valid_date(*d))
            throw db_error(error_code::internal_error,"invalid date output value");
        return {format_date(*d),false};
    }

    throw db_error(error_code::internal_error,"invalid output value");
}


void validate_output_value(const value& input,data_type type,bool nullable)
{
    bool matches = std::holds_alternative<std::monostate>(input) ? nullable :
        (type == data_type::INT && std::holds_alternative<std::int32_t>(input)) ||
        (type == data_type::FLOAT && std::holds_alternative<double>(input)) ||
        (type == data_type::VARCHAR && std::holds_alternative<std::string>(input)) ||
        (type == data_type::DATE && std::holds_alternative<date_value>(input));

    if(!matches)
        throw db_error(error_code::internal_error,"output value does not match its schema");
}


void write_csv_cell(output_writer& output,const output_cell& cell)
{
    bool quoted = cell.text.find_first_of(",\"\r\n") != std::string::npos ||
        (cell.string_value && (cell.text.empty() || cell.text == "NULL" ||
         cell.text.front() == '@' || cell.text == "!ERROR"));

    if(!quoted)
    {
        output.write(cell.text);
        return;
    }

    output.write("\"");
    std::size_t begin = 0;

    for(std::size_t i = 0;i < cell.text.size();++i)
    {
        if(cell.text[i] != '"')
            continue;

        output.write(std::string_view(cell.text).substr(begin,i - begin));
        output.write("\"\"");
        begin = i + 1;
    }

    output.write(std::string_view(cell.text).substr(begin));
    output.write("\"");
}


std::string visible_text(const output_cell& cell)
{
    std::string result;
    const char * digits = "0123456789abcdef";

    for(unsigned char character : cell.text)
    {
        switch(character)
        {
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            case '\\': result += "\\\\"; break;
            case '|': result += "\\|"; break;
            default:
                if(character < 0x20 || character == 0x7f)
                {
                    result += "\\x";
                    result += digits[character >> 4];
                    result += digits[character & 0x0f];
                }
                else
                    result += static_cast<char>(character);
        }
    }

    if(cell.string_value && (cell.text.empty() || cell.text == "NULL"))
        return '"' + result + '"';

    return result;
}


class output_table
{
private:
    output_writer& output_;
    bool interactive_;
    std::vector<std::size_t> widths_;

    void border()
    {
        output_.write("+");

        for(std::size_t width : widths_)
        {
            output_.write(std::string(width + 2,'-'));
            output_.write("+");
        }

        output_.write("\n");
    }

public:
    output_table(output_writer& output,bool interactive,const std::vector<output_cell>& headers)
        : output_(output),interactive_(interactive)
    {
        for(const output_cell& header : headers)
            widths_.push_back(std::min(std::max(visible_text(header).size(),std::size_t{12}),std::size_t{32}));

        if(interactive_)
            border();

        write_row(headers);

        if(interactive_)
            border();
    }

    void write_row(const std::vector<output_cell>& cells)
    {
        if(!interactive_)
        {
            for(std::size_t i = 0;i < cells.size();++i)
            {
                if(i != 0)
                    output_.write(",");

                write_csv_cell(output_,cells[i]);
            }

            output_.write("\n");
            return;
        }

        std::vector<std::string> text;
        std::vector<std::size_t> positions(cells.size(),0);

        for(const output_cell& cell : cells)
            text.push_back(visible_text(cell));

        bool remaining;
        do
        {
            remaining = false;
            output_.write("|");

            for(std::size_t i = 0;i < cells.size();++i)
            {
                std::size_t begin = positions[i];
                std::size_t count = 0;

                while(positions[i] < text[i].size() && count < widths_[i])
                {
                    positions[i] = next_character(text[i],positions[i]);
                    ++count;
                }

                output_.write(" ");
                output_.write(std::string_view(text[i]).substr(begin,positions[i] - begin));
                output_.write(std::string(widths_[i] - count,' '));
                output_.write(" |");
                remaining = remaining || positions[i] < text[i].size();
            }

            output_.write("\n");
        } while(remaining);
    }

    void finish(std::uint64_t count,bool show_count)
    {
        if(!interactive_)
            return;

        border();

        if(show_count)
        {
            output_.write(std::to_string(count));
            output_.write(count == 1 ? " row in set\n" : " rows in set\n");
        }
    }
};


void validate_output_row(const row& values,const result_schema& columns)
{
    if(values.size() != columns.size())
        throw db_error(error_code::internal_error,"output row has the wrong column count");

    for(std::size_t i = 0;i < values.size();++i)
        validate_output_value(values[i],columns[i].type,columns[i].nullable);
}


void write_query(output_writer& output,bool interactive,query_result& query)
{
    const result_schema& stored = query.rows.schema();

    if(query.columns.empty() || query.columns.size() != stored.size())
        throw db_error(error_code::internal_error,"invalid output schema");

    std::vector<output_cell> headers;

    for(std::size_t i = 0;i < query.columns.size();++i)
    {
        const result_column& column = query.columns[i];

        if(column.label != stored[i].label || column.type != stored[i].type || column.nullable != stored[i].nullable)
            throw db_error(error_code::internal_error,"output schema differs from its spool");

        headers.push_back({column.label,true});
    }

    std::optional<row> values = query.rows.next();

    if(values)
        validate_output_row(*values,query.columns);

    output_table table(output,interactive,headers);
    std::uint64_t count = 0;

    while(values)
    {
        if(count == std::numeric_limits<std::uint64_t>::max())
            throw db_error(error_code::resource_limit,"output row count exhausted");

        validate_output_row(*values,query.columns);
        std::vector<output_cell> cells;

        for(const value& input : *values)
            cells.push_back(format_value(input));

        table.write_row(cells);
        ++count;
        values = query.rows.next();
    }

    query.rows.finalize();
    table.finish(count,true);
}


std::string column_type_name(const column_schema& column)
{
    switch(column.type)
    {
        case data_type::INT: return "INT";
        case data_type::FLOAT: return "FLOAT";
        case data_type::VARCHAR: return "VARCHAR(" + std::to_string(column.max_length) + ")";
        case data_type::DATE: return "DATE";
    }

    throw db_error(error_code::internal_error,"invalid described column type");
}


std::string described_columns(const table_schema& table,const std::vector<column_id>& ids)
{
    if(ids.empty())
        throw db_error(error_code::internal_error,"empty described key");

    std::string result;

    for(column_id id : ids)
    {
        const column_schema * found = nullptr;

        for(const column_schema& column : table.columns)
            if(column.id == id)
                found = &column;

        if(!found)
            throw db_error(error_code::internal_error,"missing described key column");

        if(!result.empty())
            result += ", ";

        result += found->name;
    }

    return result;
}


std::string key_declaration(const std::string& kind,const std::string& name,const std::string& columns)
{
    return kind + " " + name + "(" + columns + ")";
}


void write_description(output_writer& output,bool interactive,const describe_result& description)
{
    const table_schema& schema = description.table;

    if(schema.columns.empty())
        throw db_error(error_code::internal_error,"described table has no columns");

    std::vector<std::vector<output_cell>> fields;
    std::vector<std::string> declarations;

    for(const column_schema& column : schema.columns)
    {
        bool nullable = column_nullable(schema,column);
        output_cell default_value{"NULL",false};

        if(column.has_default)
        {
            validate_output_value(column.default_value,column.type,nullable);
            default_value = format_value(column.default_value);
        }

        fields.push_back({{column.name,true},{column_type_name(column),true},
            {nullable ? "YES" : "NO",true},std::move(default_value)});
    }

    if(schema.primary_key)
        declarations.push_back(key_declaration("PRIMARY KEY",schema.primary_key->name,
            described_columns(schema,schema.primary_key->columns)) + ";");

    for(const foreign_key_schema& key : schema.foreign_keys)
    {
        const table_schema * parent = key.parent_table == schema.id ? &schema : nullptr;

        for(const table_schema& referenced : description.referenced_tables)
            if(referenced.id == key.parent_table)
                parent = &referenced;

        if(!parent || key.child_columns.size() != key.parent_columns.size())
            throw db_error(error_code::internal_error,"missing described foreign-key target");

        declarations.push_back(key_declaration("FOREIGN KEY",key.name,described_columns(schema,key.child_columns)) +
            " REFERENCES " + parent->name + "(" + described_columns(*parent,key.parent_columns) + ");");
    }

    for(const index_schema& index : schema.indexes)
        if(index.origin == index_origin::unique)
            declarations.push_back(key_declaration("UNIQUE",index.name,described_columns(schema,index.columns)) + ";");

    for(const index_schema& index : schema.indexes)
        if(index.origin == index_origin::explicit_index)
            declarations.push_back(key_declaration("INDEX",index.name,described_columns(schema,index.columns)) + ";");

    output_table table(output,interactive,{{"Field",true},{"Type",true},{"Null",true},{"Default",true}});

    for(const std::vector<output_cell>& field : fields)
        table.write_row(field);

    table.finish(0,false);

    if(!declarations.empty())
        output.write("\n");

    for(const std::string& declaration : declarations)
    {
        output.write(declaration);
        output.write("\n");
    }
}


class output_dispatch
{
private:
    output_writer& output_;
    bool interactive_;

public:
    output_dispatch(output_writer& output,bool interactive)
        : output_(output),interactive_(interactive)
    {
    }

    void operator()(command_result&)
    {
        if(interactive_)
            output_.write("Query OK\n");
    }

    void operator()(affected_rows_result& result)
    {
        if(interactive_)
        {
            output_.write(std::to_string(result.rows));
            output_.write(result.rows == 1 ? " row affected\n" : " rows affected\n");
            return;
        }

        output_.write("rows\n");
        output_.write(std::to_string(result.rows));
        output_.write("\n");
    }

    void operator()(query_result& result)
    {
        write_query(output_,interactive_,result);
    }

    void operator()(describe_result& result)
    {
        write_description(output_,interactive_,result);
    }
};


void write_outcome(std::ostream& stream,statement_outcome& outcome,bool interactive)
{
    output_cleanup cleanup(outcome);
    output_writer output(stream,interactive);

    if(failure_info * failure = std::get_if<failure_info>(&outcome))
    {
        output.write(interactive ? "ERROR: " : "!ERROR\n");
        output.write(output_message(failure->code));

        if(interactive && failure->fatal)
            output.write(" (fatal)");

        output.write("\n");
    }
    else
        std::visit(output_dispatch(output,interactive),std::get<statement_result>(outcome));

    if(!interactive)
        output.write("@\n");

    output.flush();
}

} // namespace


void write_batch(std::ostream& output,statement_outcome& outcome)
{
    write_outcome(output,outcome,false);
}


void write_interactive(std::ostream& output,statement_outcome& outcome)
{
    write_outcome(output,outcome,true);
}

}
