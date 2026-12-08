#ifndef _AETHER_GUI_DESKTOP_H
#define _AETHER_GUI_DESKTOP_H

/// \brief Initialise the desktop (draws background, creates system windows).
///
/// \return No value.
void desktop_init(void);

/// \brief Update the desktop: redraw clock, process keyboard, refresh dirty areas.
/// Called from the GUI kernel thread on each tick.
///
/// \return No value.
void desktop_tick(void);

#endif
