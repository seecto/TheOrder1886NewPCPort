// The controller's F10: Select (View, Share, Create) and Start (Menu, Options) held together.
#pragma once
#include <SDL3/SDL_gamepad.h>

struct OrderMenuChord {
    bool back = false, start = false;

    // Takes one button edge. True for the press that completes the pair, which opens or closes
    // the menu; that press belongs to the menu, not to the game.
    bool Press(Uint8 button, bool down) {
        if (button == SDL_GAMEPAD_BUTTON_BACK) {
            back = down;
        } else if (button == SDL_GAMEPAD_BUTTON_START) {
            start = down;
        } else {
            return false;
        }
        return down && back && start;
    }
};
