#ifndef __DRAW_WINDOW_MENU_H__
#define __DRAW_WINDOW_MENU_H__ 1

#include "mango/common/types.h"
#include <stdbool.h>
#include <stdint.h>

/* Compositor-drawn window menu (Close / Maximize / Minimize / Float) for one
 * client, opened by a right-click on its title bar, border or deck tab, or
 * by an xdg_toplevel.show_window_menu request. */

void window_menu_open(Client *c, double lx, double ly);
void window_menu_close(void);
bool window_menu_is_active(void);
/* The window the menu is open for, or NULL. */
Client *window_menu_client(void);
/* Returns true when the menu consumed the button event. */
bool window_menu_handle_button(uint32_t button, bool pressed);
void window_menu_motion(double lx, double ly);
/* Returns true when the key was consumed. */
bool window_menu_handle_key(uint32_t sym);
void window_menu_client_gone(Client *c);

#endif
