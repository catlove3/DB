#include <db/common/cli.h>
#include <db/common/error.h>
#include <db/execution/execution.h>
#include <db/parser/parser.h>

#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace
{

void log_failure(const db::failure_info& failure) noexcept
{
    try
    {
        std::cerr << "mydb: error code=" << db::error_code_name(failure.code);
        if (!failure.context.operation.empty())
            std::cerr << " operation=" << failure.context.operation;
        if (failure.context.path.has_value() && !failure.context.path->empty())
            std::cerr << " path=" << *failure.context.path;
        if (failure.context.os_error.has_value())
            std::cerr << " os_error=" << *failure.context.os_error;
        if (failure.context.line.has_value())
            std::cerr << " line=" << *failure.context.line;
        if (failure.context.column.has_value())
            std::cerr << " column=" << *failure.context.column;
        if (failure.completed_rows > 0)
            std::cerr << " completed_rows=" << failure.completed_rows;
        if (failure.effect == db::failure_effect::metadata_published)
            std::cerr << " effect=metadata_published";
        else if (failure.effect == db::failure_effect::completed_prefix)
            std::cerr << " effect=completed_prefix";
        else if (failure.effect == db::failure_effect::unknown)
            std::cerr << " effect=unknown";
        if (failure.fatal)
            std::cerr << " fatal=true";
        if (!failure.message.empty())
            std::cerr << ": " << failure.message;
        std::cerr << '\n';
    }
    catch (...)
    {
    }
}

bool emit_outcome(db::statement_outcome& outcome, bool batch) noexcept
{
    const bool is_command =
        std::holds_alternative<db::statement_result>(outcome) &&
        std::holds_alternative<db::command_result>(std::get<db::statement_result>(outcome));
    std::optional<std::uint64_t> committed_rows;
    if (const auto* result = std::get_if<db::statement_result>(&outcome))
    {
        if (const auto* affected = std::get_if<db::affected_rows_result>(result))
            committed_rows = affected->rows;
    }

    try
    {
        if (batch)
            db::write_batch(std::cout, outcome);
        else
            db::write_interactive(std::cout, outcome);
        return true;
    }
    catch (const std::exception& error)
    {
        try
        {
            if (committed_rows.has_value())
            {
                std::cerr << "mydb: statement already committed (" << *committed_rows
                          << " affected row(s)), but writing output failed: " << error.what() << '\n';
            }
            else if (is_command)
            {
                std::cerr << "mydb: command already completed, but writing output failed: "
                          << error.what() << '\n';
            }
            else
            {
                std::cerr << "mydb: failed to write output: " << error.what() << '\n';
            }
        }
        catch (...)
        {
        }
        return false;
    }
    catch (...)
    {
        try
        {
            std::cerr << "mydb: failed to write output\n";
        }
        catch (...)
        {
        }
        return false;
    }
}

int run_shell(db::engine& db_engine, const db::CliOptions& options)
{
    db::statement_reader reader(std::cin);
    int exit_code = 0;

    while (true)
    {
        if (!options.batch)
        {
            std::cout << "mydb> " << std::flush;
            if (!std::cout)
            {
                std::cerr << "mydb: failed to write interactive prompt\n";
                exit_code = 1;
                break;
            }
        }

        std::optional<std::string> sql;
        try
        {
            sql = reader.next();
        }
        catch (const db::db_error& error)
        {
            if (error.code() == db::error_code::io_error)
            {
                std::cerr << "mydb: failed to read standard input: " << error.what() << '\n';
                exit_code = 1;
                break;
            }
            db::failure_info failure;
            failure.code = error.code();
            failure.message = error.what();
            failure.context = error.context();
            failure.effect = db::failure_effect::unchanged;
            failure.fatal = false;
            log_failure(failure);
            db::statement_outcome outcome = std::move(failure);
            if (!emit_outcome(outcome, options.batch))
                exit_code = 1;
            // statement_reader enters a terminal failed state; do not retry it.
            break;
        }
        catch (const std::exception& error)
        {
            std::cerr << "mydb: failed to read standard input: " << error.what() << '\n';
            exit_code = 1;
            break;
        }

        if (!sql.has_value())
            break;

        bool fatal = false;
        bool output_ok = true;
        try
        {
            db::statement_outcome outcome = db_engine.execute_sql(*sql);
            if (const auto* failure = std::get_if<db::failure_info>(&outcome))
            {
                log_failure(*failure);
                fatal = failure->fatal;
            }
            output_ok = emit_outcome(outcome, options.batch);
        }
        catch (const std::exception& error)
        {
            std::cerr << "mydb: fatal execution error: " << error.what() << '\n';
            exit_code = 1;
            break;
        }

        if (!output_ok || fatal || db_engine.state() != db::engine_state::ready)
        {
            exit_code = 1;
            break;
        }
    }

    try
    {
        db_engine.shutdown();
    }
    catch (const std::exception& error)
    {
        std::cerr << "mydb: failed to shut down database engine: " << error.what() << '\n';
        exit_code = 1;
    }
    catch (...)
    {
        std::cerr << "mydb: failed to shut down database engine\n";
        exit_code = 1;
    }

    return exit_code;
}

} // namespace

int main(int argc, char* argv[])
{
    try
    {
        const db::CliOptions options = db::parse_cli(argc, argv);
        if (options.help)
        {
            db::print_help(std::cout);
            std::cout.flush();
            if (!std::cout)
            {
                std::cerr << "mydb: failed to write help output\n";
                return 1;
            }
            return 0;
        }
        if (!options.import_file.empty() && options.database.empty())
        {
            std::cerr << "mydb: --file/--table import requires --database\n";
            return 1;
        }

        db::engine_options engine_opts;
        engine_opts.data_root = options.data_directory;
        engine_opts.buffer_frames = 4096;
        engine_opts.result_buffer.memory_limit_bytes = 8 * 1024 * 1024;
        engine_opts.result_buffer.disk_limit_bytes = 128 * 1024 * 1024;
        engine_opts.result_buffer.temp_directory = std::filesystem::path(options.data_directory) / ".idbs_tmp";
        engine_opts.rid_buffer.memory_limit_bytes = 8 * 1024 * 1024;
        engine_opts.rid_buffer.disk_limit_bytes = 128 * 1024 * 1024;
        engine_opts.rid_buffer.temp_directory = std::filesystem::path(options.data_directory) / ".idbs_tmp";

        if (options.initialize)
        {
            db::engine::initialize(engine_opts);
            return 0;
        }

        db::engine db_engine(engine_opts);
        if (!options.database.empty())
        {
            try
            {
                db_engine.use_database(options.database);
            }
            catch (const std::exception& error)
            {
                std::cerr << "mydb: " << error.what() << '\n';
                try
                {
                    db_engine.shutdown();
                }
                catch (...)
                {
                }
                return 1;
            }
        }

        if (!options.import_file.empty())
        {
            int exit_code = 0;
            try
            {
                db::statement_outcome outcome =
                    db_engine.import_file(options.import_table, options.import_file, ',');
                if (const auto* failure = std::get_if<db::failure_info>(&outcome))
                {
                    log_failure(*failure);
                    exit_code = 1;
                }
            }
            catch (const std::exception& error)
            {
                std::cerr << "mydb: import failed: " << error.what() << '\n';
                exit_code = 1;
            }
            try
            {
                db_engine.shutdown();
            }
            catch (const std::exception& error)
            {
                std::cerr << "mydb: failed to shut down database engine: " << error.what() << '\n';
                exit_code = 1;
            }
            return exit_code;
        }

        return run_shell(db_engine, options);
    }
    catch (const std::exception& error)
    {
        std::cerr << "mydb: " << error.what() << '\n';
        return 1;
    }
    catch (...)
    {
        std::cerr << "mydb: fatal unknown error\n";
        return 1;
    }
}
