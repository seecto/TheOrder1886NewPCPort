#include <cassert>
#include "order_menu_chord.h"

int main() {
    OrderMenuChord chord;
    // Either button alone is the game's.
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_BACK, true));
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_BACK, false));
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_START, true));
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_START, false));
    // In either order, the second press toggles once; releases and other buttons do not.
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_BACK, true));
    assert(chord.Press(SDL_GAMEPAD_BUTTON_START, true));
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_SOUTH, true));
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_START, false));
    assert(chord.Press(SDL_GAMEPAD_BUTTON_START, true));
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_BACK, false));
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_START, false));
    assert(!chord.Press(SDL_GAMEPAD_BUTTON_START, true));
    assert(chord.Press(SDL_GAMEPAD_BUTTON_BACK, true));
}
