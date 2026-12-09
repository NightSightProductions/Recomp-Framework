// On iOS, UIKit owns the process's main thread: the real main() is host/ios/app.m's, which starts the app and
// then runs the program's own main() on a thread of its own. The file that defines that main() includes this
// header, which gives it the name app.m calls.
#pragma once

int host_game_main(int argc, char **argv);
#define main host_game_main
