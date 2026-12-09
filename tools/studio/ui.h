// Drawing the studio: menus and a toolbar along the top, a library of the debug switches on the left, the viewport
// in the middle with the logs under it, the outliner (the projects) and the details of the chosen one on the right,
// and a status bar with a command field.
#pragma once
#include "studio.h"

void ui_draw(Studio &studio);
// True if the studio draws something at this point over the game's picture (see game_view_set_studio_claims).
bool ui_claims(const Studio &studio, float x, float y);
