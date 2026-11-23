#include <db/execution/execution.h>
#include <db/parser/parser.h>
#include <cmath>
#include <limits>
#include <algorithm>
#include <utility>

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

    void validate_value(const value& input, data_type expected_type,
                        std::uint32_t max_length, bool nullable,
                        source_position position) const;
    void validate_comparison(const bound_column& left,
                             const bound_operand& right,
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

void binding_visitor::validate_value(const value& input,data_type expected_type,
    std::uint32_t max_length,bool nullable,source_position position) const
{
    if(std::holds_alternative<std::monostate>(input))
    {
        if(!nullable)
            fail(error_code::not_null_violation,"NULL in a non-null column",position);
        return;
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

void binding_visitor::validate_comparison(const bound_column& left,const bound_operand& right,
    source_position position) const
{
    if(const bound_column * column = std::get_if<bound_column>(&right))
    {
        if(left.type != column->type)
            fail(error_code::type_mismatch,"incompatible comparison columns",position);
    }
    else if(const value * literal_value = std::get_if<value>(&right))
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
           column->type == data_type::VARCHAR)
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
        if(!query.group_by || query.group_by->scope_depth != column.scope_depth ||
           query.group_by->source_index != column.source_index || query.group_by->ordinal != column.ordinal)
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


}
