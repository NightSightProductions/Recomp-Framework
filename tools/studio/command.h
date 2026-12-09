// The recomp CLI, run from the studio. Everything the studio knows or does goes through it (`recomp projects --json`,
// `recomp run`, `recomp trace` ...), so the studio and the command line can't disagree.
//
// A command runs as a child process (SDL's, so the same on every OS) with its output read a frame at a time:
// commands_poll() from the main loop hands new output and the end of each command to its callbacks.
#pragma once
#include "json.h"
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

using Environment = std::map<std::string, std::string>;

class Command {
  public:
    using Output = std::function<void(const std::string &text)>;
    using Finished = std::function<void(int status)>;

    // Starts `recomp arguments...` with extra in its environment. output gets what it prints (and first the command
    // line, as a terminal would show it); finished gets its exit status, or -1 if it couldn't start.
    static std::shared_ptr<Command> run(const std::vector<std::string> &arguments, const Environment &extra,
                                        Output output, Finished finished);

    // Starts another program (program_and_arguments[0], looked up on PATH), as run does `recomp`: for what comes
    // before the recomp CLI is there, such as cloning the framework.
    static std::shared_ptr<Command> run_program(const std::vector<std::string> &program_and_arguments, Output output,
                                                Finished finished);

    // Runs a --json command and hands over the value it printed, or a problem if it failed.
    static void json(const std::vector<std::string> &arguments,
                     std::function<void(const Json &result, const std::string &problem)> then);

    bool running() const {
        return process != nullptr;
    }
    // As Ctrl-C in a terminal: `recomp run` then closes the game it started.
    void interrupt();

    ~Command();

  private:
    friend void commands_poll();
    // Starts the process, polled from then on; one that couldn't start finishes straight away with -1.
    static std::shared_ptr<Command> start(const std::vector<std::string> &program_and_arguments,
                                          const Environment &extra, Output output, Finished finished);
    bool poll();   // false once the command has ended and said so

    struct SDL_Process *process = nullptr;
    Output output;
    Finished finished;
};

// Where the recomp script is and the Python that runs it: set once at the start.
void commands_set_script(const std::string &python, const std::string &script);
bool commands_have_script();
// Variables every command gets (RT_EMBED, for the games the studio shows).
void commands_set_shared_environment(const Environment &environment);
// Reads new output and finishes ended commands; called once a frame.
void commands_poll();
// The command line a terminal would show for these arguments and variables.
std::string command_line(const std::vector<std::string> &arguments, const Environment &extra);
