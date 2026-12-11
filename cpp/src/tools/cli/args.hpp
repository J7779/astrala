// Command-line parsing of `astrala` (argparse's parse_intermixed_args as tools/astrala_cli.py configures it).
#pragma once

#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace astrala::clitools::cli {

struct Args {
    std::optional<std::string> url, key_file, model, agent, cwd, allow, session;
    double timeout = 30;
    std::string output_format = "text";   // text | json | stream-json
    bool quiet = false;
    std::string mode = "ask";             // plan | ask | auto
    std::optional<long long> max_turns;
    bool no_tools = false;
    bool detach = false;
    long long limit = 50;
    std::vector<std::string> prompt;      // positional words
    bool help = false;                    // -h/--help was given: print help, exit 0
};

// Parses argv (without argv[0]). The error is the argparse message without the "usage:" block, for example
// "argument --mode: invalid choice: 'x' (choose from plan, ask, auto)". It never repeats an option's value
// (only the option name), so a secret typed by mistake does not end up on the terminal or in a log.
[[nodiscard]] std::expected<Args, std::string> parse_args(std::span<const std::string> argv);

// The argparse usage block ("usage: astrala-cli [-h] ...").
[[nodiscard]] std::string usage_text();

}   // namespace astrala::clitools::cli
