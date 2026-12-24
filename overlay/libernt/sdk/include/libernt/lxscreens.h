/*
 * PROJECT:     liberoxs
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     The Mac's screens as Windows' monitors, when each window has pixels of its own (--app)
 */
#pragma once

#define LX_SCREENS_MOST 16
#define LX_ROUTINE_SCREENS 0xfffe00f0    /* NtUserCallOneParam; lxagent.exe only */

typedef struct _LX_SCREENS    /* host/kagent.h, struct agent_screens */
{
    ULONG Count;
    struct
    {
        ULONG Id;       /* the same as long as the screen is there */
        RECT Place;     /* on Windows' desktop; the first is the main one, at 0,0 */
    } Screen[LX_SCREENS_MOST];
} LX_SCREENS;
