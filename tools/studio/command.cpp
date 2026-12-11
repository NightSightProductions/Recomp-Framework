#include "command.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <csignal>
#include <sys/stat.h>

static std::string python_path;
static std::string script_path;
static Environment shared_environment;
static std::vector<std::shared_ptr<Command>> live_commands;   // polled each frame until they end

void commands_set_script(const std::string &python, const std::string &script) {
    python_path = python;
    script_path = script;
}

bool commands_have_script() {
    struct stat info;
    return !script_path.empty() && stat(script_path.c_str(), &info) == 0;
}

void commands_set_shared_environment(const Environment &environment) {
    shared_environment = environment;
}

std::string command_line(const std::vector<std::string> &arguments, const Environment &extra) {
    std::string line;
    for (const auto &variable : extra)
        line += variable.first + "=" + variable.second + " ";
    line += "recomp";
    for (const auto &argument : arguments) {
        bool needs_quotes = argument.find(' ') != std::string::npos;
        line += needs_quotes ? " \"" + argument + "\"" : " " + argument;
    }
    return line;
}

// The studio's environment, with plain output (no colours, no buffering, so lines arrive as they're printed), the
// shared variables and this command's own.
static SDL_Environment *environment_for(const Environment &extra) {
    SDL_Environment *environment = SDL_CreateEnvironment(true);
    SDL_SetEnvironmentVariable(environment, "NO_COLOR", "1", true);
    SDL_SetEnvironmentVariable(environment, "PYTHONUNBUFFERED", "1", true);
    for (const auto &variable : shared_environment)
        SDL_SetEnvironmentVariable(environment, variable.first.c_str(), variable.second.c_str(), true);
    for (const auto &variable : extra)
        SDL_SetEnvironmentVariable(environment, variable.first.c_str(), variable.second.c_str(), true);
    return environment;
}

static SDL_Process *start_process(const std::vector<std::string> &program_and_arguments,
                                  SDL_Environment *environment) {
    std::vector<const char *> argv;
    for (const auto &argument : program_and_arguments)
        argv.push_back(argument.c_str());
    argv.push_back(nullptr);

    SDL_PropertiesID properties = SDL_CreateProperties();
    SDL_SetPointerProperty(properties, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, argv.data());
    SDL_SetPointerProperty(properties, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, environment);
    SDL_SetStringProperty(properties, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING,
                          SDL_GetUserFolder(SDL_FOLDER_HOME));
    SDL_SetNumberProperty(properties, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(properties, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
    SDL_SetBooleanProperty(properties, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
    SDL_Process *process = SDL_CreateProcessWithProperties(properties);
    SDL_DestroyProperties(properties);
    return process;
}

std::shared_ptr<Command> Command::start(const std::vector<std::string> &program_and_arguments,
                                        const Environment &extra, Output output, Finished finished) {
    auto command = std::make_shared<Command>();
    command->output = std::move(output);
    command->finished = std::move(finished);
    SDL_Environment *environment = environment_for(extra);
    command->process = start_process(program_and_arguments, environment);
    SDL_DestroyEnvironment(environment);
    if (!command->process) {
        command->output(std::string("couldn't start it: ") + SDL_GetError() + "\n");
        command->finished(-1);
        return command;
    }
    live_commands.push_back(command);
    return command;
}

std::shared_ptr<Command> Command::run(const std::vector<std::string> &arguments, const Environment &extra,
                                      Output output, Finished finished) {
    output("$ " + command_line(arguments, extra) + "\n\n");
    std::vector<std::string> program_and_arguments = { python_path, script_path };
    program_and_arguments.insert(program_and_arguments.end(), arguments.begin(), arguments.end());
    return start(program_and_arguments, extra, std::move(output), std::move(finished));
}

std::shared_ptr<Command> Command::run_program(const std::vector<std::string> &program_and_arguments, Output output,
                                              Finished finished) {
    std::string line = "$";
    for (const auto &argument : program_and_arguments)
        line += " " + argument;
    output(line + "\n\n");
    return start(program_and_arguments, {}, std::move(output), std::move(finished));
}

void Command::json(const std::vector<std::string> &arguments,
                   std::function<void(const Json &result, const std::string &problem)> then) {
    auto printed = std::make_shared<std::string>();
    auto first_line = std::make_shared<bool>(true);
    run(
        arguments, {},
        [printed, first_line](const std::string &text) {
            if (*first_line) {   // the echoed command line isn't the command's output
                *first_line = false;
                return;
            }
            *printed += text;
        },
        [printed, arguments, then](int status) {
            std::string problem;
            Json result = Json::parse(*printed, &problem);
            if (status != 0)
                problem = command_line(arguments, {}) + " failed (" + std::to_string(status) + "): " + *printed;
            else if (!problem.empty())
                problem = command_line(arguments, {}) + " printed something that isn't JSON: " + problem;
            then(result, problem);
        });
}

bool Command::poll() {
    if (!process)
        return false;
    SDL_IOStream *stream = (SDL_IOStream *)SDL_GetPointerProperty(SDL_GetProcessProperties(process),
                                                                  SDL_PROP_PROCESS_STDOUT_POINTER, nullptr);
    char buffer[16384];
    std::string text;
    while (stream) {
        size_t got = SDL_ReadIO(stream, buffer, sizeof buffer);
        if (got == 0)
            break;
        text.append(buffer, got);
    }
    if (!text.empty())
        output(text);
    bool ended =
        !stream || SDL_GetIOStatus(stream) == SDL_IO_STATUS_EOF || SDL_GetIOStatus(stream) == SDL_IO_STATUS_ERROR;
    int status = 0;
    if (!ended || !SDL_WaitProcess(process, false, &status))
        return true;
    SDL_DestroyProcess(process);
    process = nullptr;
    finished(status);
    return false;
}

void Command::interrupt() {
    if (!process)
        return;
#ifdef _WIN32
    SDL_KillProcess(process, false);
#else
    // SIGINT rather than SDL's SIGTERM: `recomp run` catches it and closes the game it started first.
    pid_t pid = (pid_t)SDL_GetNumberProperty(SDL_GetProcessProperties(process), SDL_PROP_PROCESS_PID_NUMBER, 0);
    if (pid > 0)
        kill(pid, SIGINT);
#endif
}

Command::~Command() {
    if (process) {
        SDL_KillProcess(process, true);
        SDL_DestroyProcess(process);
    }
}

void commands_poll() {
    // a callback may start another command, so the list is copied before going through it
    std::vector<std::shared_ptr<Command>> polling = live_commands;
    for (const auto &command : polling)
        if (!command->poll())
            live_commands.erase(std::remove(live_commands.begin(), live_commands.end(), command), live_commands.end());
}
