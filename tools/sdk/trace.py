"""`recomp trace`: a profiler's trace of the running game (on macOS, an Instruments trace recorded with xctrace).

The game is the project's newest app, already running (`recomp run`, or the studio); --pid names another process.
With --device it is the project's iOS app running on that iPhone, iPad or simulator (`recomp run --platform ios
--device ID` starts it there). The trace goes to the project's build/traces/ folder and opens in the profiler when it
is done.
"""
import time
from pathlib import Path

from . import graphics, host, theme, workflow

KIND_DESCRIPTIONS = {
    "cpu": "where the CPU's time goes, function by function",
    "gpu": "the GPU's work: command buffers, encoders, shaders, frame times",
    "memory": "allocations, and what holds the memory",
    "system": "threads, system calls, virtual memory and scheduling",
}


def find_game(project):
    """The pid of the project's game, running from its newest app."""
    app = workflow.newest_app(project)
    executable = host.app_executable(app)
    running = host.running_processes(executable)
    if not running:
        raise workflow.WorkflowError("%s isn't running: start it first (recomp run)" % app.name)
    return running[0]


def find_game_on_device(project, device_id):
    """The process name of the project's iOS app, as it runs on the device: the newest build for its platform."""
    from . import devices, platforms
    device = devices.find(device_id)
    choice, _ = graphics.pick(project, None)
    app = workflow.newest_app(project, platforms.build_folder(choice.build_folder, device["platform"]))
    return host.ios_executable_name(app)


def run(arguments):
    theme.banner("Trace")
    try:
        project = workflow.find_project(arguments.project or ".")
        if arguments.device:
            pid = arguments.pid or find_game_on_device(project, arguments.device)
            theme.item("device", arguments.device)
        else:
            pid = arguments.pid or find_game(project)
        traces = Path(project) / "build" / "traces"
        traces.mkdir(parents=True, exist_ok=True)
        output = traces / ("%s-%s.trace" % (arguments.kind, time.strftime("%Y%m%d-%H%M%S")))
        theme.item("process", str(pid))
        theme.item("trace", "%s: %s" % (arguments.kind, KIND_DESCRIPTIONS[arguments.kind]))
        theme.item("for", "%d seconds" % arguments.seconds)
        theme.item("into", str(output))
        print(flush=True)
        status = host.record_trace(pid, arguments.kind, arguments.seconds, output, arguments.device)
        if status != 0:
            theme.error("the profiler stopped with status %d" % status)
            return status
        theme.ok("recorded %s" % output.name)
        if not arguments.no_open:
            host.open_trace(output)
        return 0
    except (workflow.WorkflowError, graphics.GraphicsError, host.Unsupported) as problem:
        theme.error(str(problem))
        return 1


def add_command(commands):
    trace = commands.add_parser("trace", help="a profiler's trace of the running game (Instruments on macOS)")
    trace.add_argument("kind", nargs="?", choices=sorted(KIND_DESCRIPTIONS), default="cpu",
                       help="what to record (default cpu): " +
                            "; ".join("%s, %s" % pair for pair in KIND_DESCRIPTIONS.items()))
    trace.add_argument("--seconds", type=int, default=10, help="how long to record (default 10)")
    trace.add_argument("--pid", help="the process to trace, its pid (or on a device its name; default: the "
                                     "project's running game)")
    trace.add_argument("--device", metavar="ID", help="on this iPhone, iPad or simulator (`recomp devices`)")
    trace.add_argument("--no-open", action="store_true", help="don't open the trace when it is done")
    trace.add_argument("-C", "--project", help="the project's folder (default: the one around this folder)")
    trace.set_defaults(handler=run)
