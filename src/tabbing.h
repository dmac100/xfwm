/*
        This program is free software; you can redistribute it and/or modify
        it under the terms of the GNU General Public License as published by
        the Free Software Foundation; either version 2, or (at your option)
        any later version.

        This program is distributed in the hope that it will be useful,
        but WITHOUT ANY WARRANTY; without even the implied warranty of
        MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
        GNU General Public License for more details.

        Window tabs and split panels.
 */

#ifndef INC_TABBING_H
#define INC_TABBING_H

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <gdk/gdk.h>
#include <X11/Xlib.h>

#include "client.h"
#include "display.h"
#include "screen.h"

/* the edges of a frame that a resize may move */
#define TAB_EDGE_LEFT           (1 << 0)
#define TAB_EDGE_RIGHT          (1 << 1)
#define TAB_EDGE_TOP            (1 << 2)
#define TAB_EDGE_BOTTOM         (1 << 3)

typedef struct _TabDock TabDock;
typedef struct _TabNode TabNode;

/* A node of a dock: either a split in two, or a panel holding tabbed windows */
struct _TabNode
{
    TabDock *dock;
    TabNode *parent;
    /* a split has two children, a panel has none */
    TabNode *child[2];
    gboolean side_by_side;
    gdouble ratio;
    Window splitter;
    GdkRectangle splitter_rect;
    /* what the splitter was last drawn for, so a move does not draw it again */
    gint drawn_width;
    gint drawn_height;
    gint drawn_state;
    /* a panel's windows, in tab order, and the one that is shown */
    GList *clients;
    Client *current;
    /* the area of the node: the outer edges of the frames in it */
    GdkRectangle rect;
    /* where the tabs are in the frame of the shown window */
    gint tab_x0;
    gint tab_x1;
};

/* A group of windows that share one area of the screen and behave as one */
struct _TabDock
{
    ScreenInfo *screen_info;
    TabNode *root;
    GdkRectangle rect;
    gboolean maximized;
    GdkRectangle restore;
};

/* layout */
gboolean                 tabbingIsDocked                        (Client *);
gboolean                 tabbingIsTabbed                        (Client *);
void                     tabbingSampleColor                     (ScreenInfo *,
                                                                 int,
                                                                 GdkRGBA *);
void                     tabbingSampleBorder                    (ScreenInfo *,
                                                                 int,
                                                                 int,
                                                                 GdkRGBA *);
gboolean                 tabbingShowsButton                     (Client *,
                                                                 gboolean);
guint                    tabbingSplitEdges                      (Client *);
gboolean                 tabbingSplitRect                       (Client *,
                                                                 GdkRectangle *);
gboolean                 tabbingIsHidden                        (Client *);
gboolean                 tabbingSameDock                        (Client *,
                                                                 Client *);
void                     tabbingMakeCurrent                     (Client *);
void                     tabbingCycle                           (Client *,
                                                                 gint,
                                                                 guint32);
Client                  *tabbingTabAt                           (Client *,
                                                                 gint);

/* keeping a dock together */
void                     tabbingIconify                         (Client *,
                                                                 guint);
void                     tabbingDeiconify                       (Client *);
void                     tabbingSetWorkspace                    (Client *,
                                                                 guint,
                                                                 gboolean);
void                     tabbingStick                           (Client *,
                                                                 gboolean);
void                     tabbingSetLayer                        (Client *,
                                                                 guint);
void                     tabbingRaise                           (Client *,
                                                                 Window);
void                     tabbingLower                           (Client *,
                                                                 Window);
gboolean                 tabbingToggleMaximized                 (Client *,
                                                                 gint,
                                                                 gint,
                                                                 int);

/* geometry changes */
void                     tabbingBeginUserOp                     (Client *,
                                                                 guint);
void                     tabbingEndUserOp                       (void);
void                     tabbingConfigured                      (Client *);
void                     tabbingQueueLayout                     (ScreenInfo *);
void                     tabbingWorkareaChanged                 (ScreenInfo *);
void                     tabbingThemeChanged                    (ScreenInfo *);

/* window lifecycle */
void                     tabbingClientLeaving                   (Client *);
void                     tabbingRemoveClient                    (Client *);
void                     tabbingShutdown                        (ScreenInfo *);

/* stacking, visibility and decorations */
void                     tabbingKeepTabsTogether                (ScreenInfo *);
void                     tabbingRestack                         (ScreenInfo *);
void                     tabbingUpdateVisibility                (ScreenInfo *);
void                     tabbingRedraw                          (Client *);

/* mouse */
void                     tabbingDrag                            (Client *,
                                                                 XfwmEventButton *);
void                     tabbingToggleSplit                     (ScreenInfo *);
void                     tabbingCenterWindow                    (Client *);
gboolean                 tabbingSplitterButtonPress             (DisplayInfo *,
                                                                 XfwmEventButton *);

#endif /* INC_TABBING_H */
