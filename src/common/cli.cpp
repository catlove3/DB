#include "db/common/cli.h"
#include "db/common/error.h"

#include <utility>

namespace db {

namespace {
// Return an owning invalid_argument diagnostic; the caller throws it.
db_error cli_error(std::string message) {
    error_context context;
    context.operation = "parse_cli";
    return db_error(error_code::invalid_argument, std::move(message), std::move(context));
}
}

/*
    STRUCT : CLI OPTIONS
    docs:
        Keep process arguments separate from engine/catalog interfaces; own all option strings.
        parse_cli reads borrowed NUL-terminated argv entries starting at argv[1].
        It only returns configuration: no database opening, directory creation or file import.

    fields:
        help/batch/initialize : Boolean switches, initially false.
        data_directory        : Storage path text, initially "./data".
        database              : Requested database name, initially empty.
        import_file/table     : Paired import source and destination names, initially empty.

    functions:
        parse_cli : Parse arguments, with the last occurrence winning for value options.
                    --help skips final combination checks, but not unknown options or missing values.

    errors:
        Unknown options, missing/empty values, values starting with '-', unpaired --file/--table,
        or --init combined with database/import -> invalid_argument with operation=parse_cli.
        Paths, SQL and database-name existence are not validated. argv and persistent state are unchanged.
        String allocation failures propagate; no partially filled options are returned.
*/
CliOptions parse_cli(int argc, char* argv[]) {
    CliOptions options;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        // Validate before advancing i; return an owning copy of the following argument.
        const auto read_value = [&]() -> std::string {
            if (i + 1 >= argc || argv[i + 1][0] == '\0' || argv[i + 1][0] == '-') {
                throw cli_error("missing value for " + argument);
            }
            return argv[++i];
        };

        if (argument == "-h" || argument == "--help") {
            options.help = true;
        } else if (argument == "-b" || argument == "--batch") {
            options.batch = true;
        } else if (argument == "--init") {
            options.initialize = true;
        } else if (argument == "--data_dir") {
            options.data_directory = read_value();
        } else if (argument == "-d" || argument == "--database") {
            options.database = read_value();
        } else if (argument == "-f" || argument == "--file") {
            options.import_file = read_value();
        } else if (argument == "-t" || argument == "--table") {
            options.import_table = read_value();
        } else {
            throw cli_error("unknown argument: " + argument);
        }
    }

    if (options.help) {
        return options;
    }
    if (options.import_file.empty() != options.import_table.empty()) {
        throw cli_error("--file and --table must be supplied together");
    }
    if (options.initialize && (!options.database.empty() || !options.import_file.empty())) {
        throw cli_error("--init cannot be combined with database selection or import");
    }
    return options;
}

/*
    FUNCTION : PRINT HELP
    docs:
        Write usage for the currently supported shell to a borrowed output stream.
        Do not close or explicitly flush the stream; it must outlive the call.

    errors:
        Stream failures follow output.exceptions(): set flags or throw ios_base::failure.
        Already written output is not rolled back after a failure.
*/
void print_help(std::ostream& output) {
    output << "Usage: mydb [options]\n"
              "IDBS C++17 database engine shell.\n\n"
              "  -h, --help              Show this help and exit without opening storage\n"
              "  -b, --batch             Read SQL without prompts and emit CSV blocks terminated by @\n"
              "      --init              Initialize or reset the data directory and exit\n"
              "      --data_dir PATH     Storage data directory (default: ./data)\n"
              "  -d, --database NAME     Select an existing database on startup\n"
              "  -f, --file PATH         Import a delimited file into --table (requires --database and --table)\n"
              "  -t, --table NAME        Import target table (requires --file)\n\n"
              "Type exit on its own line or send EOF to shut down cleanly.\n";
}

}  // namespace db
