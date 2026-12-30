// What vp_wait reports and what other threads post to it, as the code of an SDL user event.
// src/loop.blood has the same table, and a test compares the two.
#pragma once

enum {
    EVENT_NONE = 0, // from a thread: a watched socket is ready
    EVENT_QUIT = 1,
    EVENT_EXPOSED = 2,
    EVENT_KEY_DOWN = 3,
    EVENT_KEY_UP = 4,
    EVENT_BUTTON_DOWN = 5,
    EVENT_BUTTON_UP = 6,
    EVENT_MOTION = 7,
    EVENT_WHEEL = 8,
    EVENT_BLURRED = 9,
    EVENT_FOCUSED = 10,
    EVENT_LEFT = 11,
    EVENT_JOB_DONE = 12,
    EVENT_SLEEPING = 13,
    EVENT_WOKE = 14,
    EVENT_LOCK_ASKED = 15,
    EVENT_DISPLAYS = 16,
    EVENT_SOUND = 17,
    EVENT_FLIP = 18, // handled in vp_wait
    EVENT_REPLY = 19, // only wakes the loop, which asks the bus every turn
    EVENT_SHOT_SAVED = 20,
    EVENT_TOUCH_DOWN = 21,
    EVENT_TOUCH_UP = 22,
    EVENT_TOUCH_MOTION = 23,
    EVENT_TOUCH_CANCEL = 24,
    EVENT_TOUCH_CHANGED = 25,
    EVENT_TEXT_INPUT = 26,
    EVENT_TEXT_EDIT = 27,
    EVENT_DRAGGED = 30,
};
