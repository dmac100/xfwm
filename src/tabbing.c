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

        Every window keeps its own frame. Windows that share a panel are on top
        of each other, and only the frame of the current one is mapped; its
        titlebar shows the tabs. A dock is a tree of splits with a panel in every
        leaf, with a splitter window between the two halves of each split. A dock
        always has at least two windows: when it is down to one, that window is
        an ordinary window again.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/extensions/shape.h>

#include <glib.h>
#include <gdk/gdk.h>
#include <gtk/gtk.h>
#include <cairo/cairo-xlib.h>

#include "screen.h"
#include "client.h"
#include "compositor.h"
#include "display.h"
#include "event_filter.h"
#include "focus.h"
#include "frame.h"
#include "hints.h"
#include "misc.h"
#include "mypixmap.h"
#include "netwm.h"
#include "placement.h"
#include "settings.h"
#include "stacking.h"
#include "transients.h"
#include "ui_style.h"
#include "tabbing.h"

#define SPLITTER_SIZE           6
/* the part of a window's body, from each edge, that splits it */
#define SPLIT_EDGE              0.3
#define DRAG_THRESHOLD          8
#define INDICATOR_LINE          3
/* the smallest useful client area of a panel */
#define PANEL_MIN_WIDTH         80
#define PANEL_MIN_HEIGHT        40

#define DRAG_POINTER_EVENT_MASK (PointerMotionMask | ButtonMotionMask | ButtonReleaseMask)

typedef enum
{
    DROP_NONE,          /* nothing happens */
    DROP_FLOAT,         /* the window leaves its dock and floats where the pointer is */
    DROP_TAB,           /* into the tabs of the target */
    DROP_LEFT,          /* the others split the target on that side */
    DROP_RIGHT,
    DROP_TOP,
    DROP_BOTTOM
}
DropZone;

typedef struct
{
    DropZone zone;
    Window target;
    gint index;
    gboolean bar;
    GdkRectangle indicator;
}
TabDrop;

typedef struct
{
    ScreenInfo *screen_info;
    Window xwindow;
    Colormap colormap;
    Visual *visual;
    int depth;
    gboolean argb;
    gboolean mapped;
}
Indicator;

typedef struct
{
    ScreenInfo *screen_info;
    Window window;
    gint button;
    gint x0, y0;
    gint x, y;
    gboolean dragging;
    gboolean cancelled;
    Indicator *indicator;
}
DragData;

typedef struct
{
    ScreenInfo *screen_info;
    Window splitter;
    gint offset;
    gdouble cancel_ratio;
}
SplitterData;

static GList *docks = NULL;

/* guards against handling our own changes as if somebody else had made them */
static gint applying = 0;
static gboolean iconifying = FALSE;
static gboolean deiconifying = FALSE;
static gboolean moving_workspace = FALSE;
static gboolean sticking = FALSE;
static gboolean layering = FALSE;
static gboolean raising = FALSE;
static gboolean lowering = FALSE;

/* the window being moved or resized by the user */
static Client *user_op_client = NULL;
static guint user_op_edges = 0;

static guint layout_idle_id = 0;

static void tabbingApply (TabDock *dock, gboolean redraw);

/* ------------------------------------------------------------------ the tree */

static gboolean
nodeIsPanel (TabNode *node)
{
    return node->child[0] == NULL;
}

static void
nodePanels (TabNode *node, GList **list)
{
    if (nodeIsPanel (node))
    {
        *list = g_list_append (*list, node);
    }
    else
    {
        nodePanels (node->child[0], list);
        nodePanels (node->child[1], list);
    }
}

static void
nodeSplits (TabNode *node, GList **list)
{
    if (!nodeIsPanel (node))
    {
        *list = g_list_append (*list, node);
        nodeSplits (node->child[0], list);
        nodeSplits (node->child[1], list);
    }
}

/* all windows of a dock; free with g_list_free() */
static GList *
dockClients (TabDock *dock)
{
    GList *panels = NULL;
    GList *members = NULL;
    GList *l;

    nodePanels (dock->root, &panels);
    for (l = panels; l; l = l->next)
    {
        members = g_list_concat (members, g_list_copy (((TabNode *) l->data)->clients));
    }
    g_list_free (panels);

    return members;
}

/* the shown window of every panel; free with g_list_free() */
static GList *
dockCurrents (TabDock *dock)
{
    GList *panels = NULL;
    GList *members = NULL;
    GList *l;

    nodePanels (dock->root, &panels);
    for (l = panels; l; l = l->next)
    {
        members = g_list_append (members, ((TabNode *) l->data)->current);
    }
    g_list_free (panels);

    return members;
}

static TabNode *
nodeFromSplitter (Window window)
{
    GList *d, *l, *splits;
    TabNode *found = NULL;

    for (d = docks; d && !found; d = d->next)
    {
        splits = NULL;
        nodeSplits (((TabDock *) d->data)->root, &splits);
        for (l = splits; l; l = l->next)
        {
            if (((TabNode *) l->data)->splitter == window)
            {
                found = l->data;
                break;
            }
        }
        g_list_free (splits);
    }

    return found;
}

gboolean
tabbingIsDocked (Client *c)
{
    return (c->tab_node != NULL);
}

/* whether the titlebar of the window shows tabs */
gboolean
tabbingIsTabbed (Client *c)
{
    return (c->tab_node != NULL && c->tab_node->clients->next != NULL);
}

static guint
nodeSplitEdges (TabNode *split, const GdkRectangle *r)
{
    guint edges = 0;

    if (split == NULL || split->child[0] == NULL)
    {
        return 0;
    }
    if (split->splitter_rect.width > 0 && split->splitter_rect.height > 0)
    {
        const GdkRectangle *s = &split->splitter_rect;
        gboolean overlap_y = (s->y < r->y + r->height && r->y < s->y + s->height);
        gboolean overlap_x = (s->x < r->x + r->width && r->x < s->x + s->width);

        if (overlap_y && s->x + s->width == r->x)
            edges |= TAB_EDGE_LEFT;
        if (overlap_y && r->x + r->width == s->x)
            edges |= TAB_EDGE_RIGHT;
        if (overlap_x && s->y + s->height == r->y)
            edges |= TAB_EDGE_TOP;
        if (overlap_x && r->y + r->height == s->y)
            edges |= TAB_EDGE_BOTTOM;
    }
    return edges | nodeSplitEdges (split->child[0], r) | nodeSplitEdges (split->child[1], r);
}

/*
 * Whether the window shows the menu, hide and maximize buttons: of the windows of a
 * group, the top left one has those on the left, and the top right one those on the right.
 */
gboolean
tabbingShowsButton (Client *c, gboolean on_left)
{
    TabNode *panel = c->tab_node;
    TabDock *dock;

    if (panel == NULL)
    {
        return TRUE;
    }
    dock = panel->dock;
    if (panel->rect.y > dock->rect.y)
    {
        return FALSE;
    }
    if (on_left)
    {
        return panel->rect.x <= dock->rect.x;
    }
    return panel->rect.x + panel->rect.width >= dock->rect.x + dock->rect.width;
}

/* the edges of the window's panel that touch a splitter */
guint
tabbingSplitEdges (Client *c)
{
    if (c->tab_node == NULL || c->tab_node->dock == NULL)
    {
        return 0;
    }
    return nodeSplitEdges (c->tab_node->dock->root, &c->tab_node->rect);
}

/* the area of the whole group when the window is in one that is split */
gboolean
tabbingSplitRect (Client *c, GdkRectangle *rect)
{
    if (c->tab_node == NULL || c->tab_node->dock == NULL ||
        nodeIsPanel (c->tab_node->dock->root))
    {
        return FALSE;
    }
    *rect = c->tab_node->dock->rect;
    return TRUE;
}

/* whether the window is behind another tab */
gboolean
tabbingIsHidden (Client *c)
{
    return (c->tab_node != NULL && c->tab_node->current != c);
}

gboolean
tabbingSameDock (Client *c1, Client *c2)
{
    return (c1->tab_node != NULL && c2->tab_node != NULL &&
            c1->tab_node->dock == c2->tab_node->dock);
}

/* ------------------------------------------------------------------ layout */

static void
nodeMinSize (TabNode *node, gint *width, gint *height)
{
    gint w0, h0, w1, h1;
    GList *l;

    if (!nodeIsPanel (node))
    {
        nodeMinSize (node->child[0], &w0, &h0);
        nodeMinSize (node->child[1], &w1, &h1);
        *width = node->side_by_side ? w0 + SPLITTER_SIZE + w1 : MAX (w0, w1);
        *height = node->side_by_side ? MAX (h0, h1) : h0 + SPLITTER_SIZE + h1;
        return;
    }

    *width = 0;
    *height = 0;
    for (l = node->clients; l; l = l->next)
    {
        Client *c = l->data;
        gint w = PANEL_MIN_WIDTH;
        gint h = PANEL_MIN_HEIGHT;

        if (c->size->flags & PMinSize)
        {
            w = MAX (w, c->size->min_width);
            h = MAX (h, c->size->min_height);
        }
        *width = MAX (*width, w + frameDecorationLeft (c->screen_info) + frameDecorationRight (c->screen_info));
        *height = MAX (*height, h + frameDecorationTop (c->screen_info) + frameDecorationBottom (c->screen_info));
    }
}

/* the size of the first half of a split that has "available" pixels to share */
static gint
nodeFirstSize (TabNode *node, gint available)
{
    gint w0, h0, w1, h1, min0, min1, first;

    nodeMinSize (node->child[0], &w0, &h0);
    nodeMinSize (node->child[1], &w1, &h1);
    min0 = node->side_by_side ? w0 : h0;
    min1 = node->side_by_side ? w1 : h1;

    first = (gint) (available * node->ratio + 0.5);
    if (first > available - min1)
    {
        first = available - min1;
    }
    if (first < min0)
    {
        first = min0;
    }

    return CLAMP (first, 1, MAX (available - 1, 1));
}

static void
nodeLayout (TabNode *node, GdkRectangle rect)
{
    GdkRectangle first, second;
    gint size;

    node->rect = rect;
    if (nodeIsPanel (node))
    {
        return;
    }

    first = second = node->splitter_rect = rect;
    if (node->side_by_side)
    {
        size = nodeFirstSize (node, rect.width - SPLITTER_SIZE);
        first.width = size;
        node->splitter_rect.x = rect.x + size;
        node->splitter_rect.width = SPLITTER_SIZE;
        second.x = rect.x + size + SPLITTER_SIZE;
        second.width = MAX (rect.width - size - SPLITTER_SIZE, 1);
    }
    else
    {
        size = nodeFirstSize (node, rect.height - SPLITTER_SIZE);
        first.height = size;
        node->splitter_rect.y = rect.y + size;
        node->splitter_rect.height = SPLITTER_SIZE;
        second.y = rect.y + size + SPLITTER_SIZE;
        second.height = MAX (rect.height - size - SPLITTER_SIZE, 1);
    }
    nodeLayout (node->child[0], first);
    nodeLayout (node->child[1], second);
}

/* gives a window the area of its panel */
static void
placeClient (Client *c, GdkRectangle rect, gboolean redraw)
{
    XWindowChanges wc;

    if (FLAG_TEST (c->flags, CLIENT_FLAG_FULLSCREEN))
    {
        return;
    }

    wc.x = rect.x + frameLeft (c);
    wc.y = rect.y + frameTop (c);
    wc.width = MAX (rect.width - frameLeft (c) - frameRight (c), 1);
    wc.height = MAX (rect.height - frameTop (c) - frameBottom (c), 1);

    if (!redraw && wc.x == c->x && wc.y == c->y && wc.width == c->width && wc.height == c->height)
    {
        return;
    }

    applying++;
    /* set the fields too: clientConfigure() leaves the position alone during a move */
    c->x = wc.x;
    c->y = wc.y;
    /* as a request of the application, so size increments don't leave gaps */
    clientConfigure (c, &wc, CWX | CWY | CWWidth | CWHeight,
                     CFG_REQUEST | CFG_NOTIFY | (redraw ? CFG_FORCE_REDRAW : NO_CFG_FLAG));
    applying--;
}

/* ------------------------------------------------------------------ splitters */

static void
sampleThemeColorAt (ScreenInfo *screen_info, int state, GdkRGBA *rgba, gboolean top)
{
    Display *dpy = myScreenGetXDisplay (screen_info);
    xfwmPixmap *pm;
    XImage *image;
    XColor color;

    /* the middle of the titlebar's background, so splitters follow the theme */
    pm = &screen_info->sides_stretch[SIDE_TOP][state];
    if (xfwmPixmapNone (pm))
    {
        pm = &screen_info->title[TITLE_3][state];
    }

    if (!getUIStyleColor (myScreenGetGtkWidget (screen_info), "bg", "normal", rgba))
    {
        gdk_rgba_parse (rgba, "#808080");
    }
    if (xfwmPixmapNone (pm))
    {
        return;
    }

    myDisplayErrorTrapPush (screen_info->display_info);
    image = XGetImage (dpy, pm->pixmap, pm->width / 2, top ? 0 : pm->height / 2, 1, 1, AllPlanes, ZPixmap);
    if (image)
    {
        color.pixel = XGetPixel (image, 0, 0);
        XQueryColor (dpy, screen_info->cmap, &color);
        rgba->red = color.red / 65535.0;
        rgba->green = color.green / 65535.0;
        rgba->blue = color.blue / 65535.0;
        rgba->alpha = 1.0;
        XDestroyImage (image);
    }
    myDisplayErrorTrapPopIgnored (screen_info->display_info);
}

/* the color of the 1px outline at the outside of a side of the frame */
void
tabbingSampleBorder (ScreenInfo *screen_info, int side, int state, GdkRGBA *rgba)
{
    Display *dpy = myScreenGetXDisplay (screen_info);
    xfwmPixmap *pm = &screen_info->sides_stretch[side][state];
    XImage *image;
    XColor color;

    if (xfwmPixmapNone (pm))
    {
        pm = &screen_info->sides[side][state];
    }
    sampleThemeColorAt (screen_info, state, rgba, TRUE);
    if (xfwmPixmapNone (pm))
    {
        return;
    }
    myDisplayErrorTrapPush (screen_info->display_info);
    image = XGetImage (dpy, pm->pixmap, side == SIDE_RIGHT ? pm->width - 1 : 0, pm->height / 2, 1, 1, AllPlanes, ZPixmap);
    if (image)
    {
        color.pixel = XGetPixel (image, 0, 0);
        XQueryColor (dpy, screen_info->cmap, &color);
        rgba->red = color.red / 65535.0;
        rgba->green = color.green / 65535.0;
        rgba->blue = color.blue / 65535.0;
        rgba->alpha = 1.0;
        XDestroyImage (image);
    }
    myDisplayErrorTrapPopIgnored (screen_info->display_info);
}

static void
sampleThemeColor (ScreenInfo *screen_info, int state, GdkRGBA *rgba)
{
    sampleThemeColorAt (screen_info, state, rgba, FALSE);
}

void
tabbingSampleColor (ScreenInfo *screen_info, int state, GdkRGBA *rgba)
{
    sampleThemeColor (screen_info, state, rgba);
}

static void
splitterDraw (TabNode *node)
{
    ScreenInfo *screen_info = node->dock->screen_info;
    Display *dpy = myScreenGetXDisplay (screen_info);
    gint width = node->splitter_rect.width;
    gint height = node->splitter_rect.height;
    cairo_surface_t *surface;
    cairo_t *cr;
    xfwmPixmap pm;
    GdkRGBA base, ink, edge;
    Client *focus;
    int state, i;

    if (width < 1 || height < 1)
    {
        return;
    }

    focus = clientGetFocus ();
    state = (focus && focus->tab_node && focus->tab_node->dock == node->dock) ? ACTIVE : INACTIVE;
    sampleThemeColor (screen_info, state, &base);
    sampleThemeColorAt (screen_info, state, &edge, TRUE);
    ink = screen_info->title_colors[state];

    xfwmPixmapInit (screen_info, &pm);
    xfwmPixmapCreate (screen_info, &pm, width, height);
    surface = xfwmPixmapCreateSurface (&pm, FALSE);
    cr = cairo_create (surface);

    gdk_cairo_set_source_rgba (cr, &base);
    cairo_paint (cr);

    /* the ends keep a pixel border like the top of the titlebar, with the bevel between */
    gdk_cairo_set_source_rgba (cr, &edge);
    if (node->side_by_side)
    {
        cairo_rectangle (cr, 0, 0, width, 1);
        cairo_rectangle (cr, 0, height - 1, width, 1);
    }
    else
    {
        /* the outline of the window edges continues along the ends that meet them */
        GdkRGBA outline;

        if (node->splitter_rect.x <= node->dock->rect.x)
        {
            tabbingSampleBorder (screen_info, SIDE_LEFT, state, &outline);
            gdk_cairo_set_source_rgba (cr, &outline);
            cairo_rectangle (cr, 0, 0, 1, height);
            cairo_fill (cr);
        }
        if (node->splitter_rect.x + node->splitter_rect.width >= node->dock->rect.x + node->dock->rect.width)
        {
            tabbingSampleBorder (screen_info, SIDE_RIGHT, state, &outline);
            gdk_cairo_set_source_rgba (cr, &outline);
            cairo_rectangle (cr, width - 1, 0, 1, height);
            cairo_fill (cr);
        }
        gdk_cairo_set_source_rgba (cr, &edge);
    }
    cairo_fill (cr);

    /* bevel along the long sides */
    cairo_set_source_rgba (cr, 1, 1, 1, 0.25);
    if (node->side_by_side)
    {
        cairo_rectangle (cr, 0, 1, 1, height - 2);
    }
    else
    {
        cairo_rectangle (cr, 0, 0, width, 1);
    }
    cairo_fill (cr);
    cairo_set_source_rgba (cr, 0, 0, 0, 0.35);
    if (node->side_by_side)
    {
        cairo_rectangle (cr, width - 1, 1, 1, height - 2);
    }
    else
    {
        cairo_rectangle (cr, 0, height - 1, width, 1);
    }
    cairo_fill (cr);

    /* a grip in the middle, in the color of the title text */
    cairo_set_source_rgba (cr, ink.red, ink.green, ink.blue, 0.8);
    for (i = -2; i <= 2; i++)
    {
        if (node->side_by_side)
        {
            cairo_rectangle (cr, width / 2 - 1, height / 2 + i * 5 - 1, 2, 2);
        }
        else
        {
            cairo_rectangle (cr, width / 2 + i * 5 - 1, height / 2 - 1, 2, 2);
        }
    }
    cairo_fill (cr);

    cairo_destroy (cr);
    cairo_surface_destroy (surface);

    XSetWindowBackgroundPixmap (dpy, node->splitter, pm.pixmap);
    XClearWindow (dpy, node->splitter);
    xfwmPixmapFree (&pm);
}

static void
splitterCreate (TabNode *node)
{
    ScreenInfo *screen_info = node->dock->screen_info;
    DisplayInfo *display_info = screen_info->display_info;
    XSetWindowAttributes attributes;

    attributes.override_redirect = True;
    attributes.event_mask = ButtonPressMask;
    attributes.cursor = myDisplayGetCursorResize (display_info,
                                                  CORNER_COUNT + (node->side_by_side ? SIDE_LEFT : SIDE_TOP));
    node->splitter = XCreateWindow (myScreenGetXDisplay (screen_info), screen_info->xroot,
                                    -10, -10, 1, 1, 0, CopyFromParent, InputOutput, CopyFromParent,
                                    CWOverrideRedirect | CWEventMask | CWCursor, &attributes);
}

static gboolean
dockIsVisible (TabDock *dock)
{
    GList *members, *l;
    gboolean visible = FALSE;

    members = dockCurrents (dock);
    for (l = members; l; l = l->next)
    {
        Client *c = l->data;
        if (FLAG_TEST (c->xfwm_flags, XFWM_FLAG_VISIBLE) && !FLAG_TEST (c->flags, CLIENT_FLAG_FULLSCREEN))
        {
            visible = TRUE;
        }
    }
    g_list_free (members);

    return visible;
}

/* puts every splitter just below the topmost window of its dock */
void
tabbingRestack (ScreenInfo *screen_info)
{
    GList *d, *s, *l, *splits;
    XWindowChanges changes;

    for (d = docks; d; d = d->next)
    {
        TabDock *dock = d->data;
        Client *top = NULL;

        if (dock->screen_info != screen_info)
        {
            continue;
        }
        for (l = screen_info->windows_stack; l; l = l->next)
        {
            Client *c = l->data;
            if (c->tab_node && c->tab_node->dock == dock && c->tab_node->current == c)
            {
                top = c;
            }
        }
        if (!top)
        {
            continue;
        }

        splits = NULL;
        nodeSplits (dock->root, &splits);
        myDisplayErrorTrapPush (screen_info->display_info);
        for (s = splits; s; s = s->next)
        {
            changes.sibling = top->frame;
            changes.stack_mode = Below;
            XConfigureWindow (myScreenGetXDisplay (screen_info), ((TabNode *) s->data)->splitter,
                              CWSibling | CWStackMode, &changes);
        }
        myDisplayErrorTrapPopIgnored (screen_info->display_info);
        g_list_free (splits);
    }
}

static void
splitterDrawIfNeeded (TabNode *node, gboolean force)
{
    Client *focus = clientGetFocus ();
    gint state = (focus && focus->tab_node && focus->tab_node->dock == node->dock) ? ACTIVE : INACTIVE;

    if (!force && node->drawn_width == node->splitter_rect.width &&
        node->drawn_height == node->splitter_rect.height && node->drawn_state == state)
    {
        return;
    }
    node->drawn_width = node->splitter_rect.width;
    node->drawn_height = node->splitter_rect.height;
    node->drawn_state = state;
    splitterDraw (node);
}

static void
dockUpdateSplitters (TabDock *dock, gboolean redraw)
{
    Display *dpy = myScreenGetXDisplay (dock->screen_info);
    GList *splits = NULL;
    GList *s;
    gboolean visible;

    visible = dockIsVisible (dock);
    nodeSplits (dock->root, &splits);
    for (s = splits; s; s = s->next)
    {
        TabNode *node = s->data;

        /* a split that has not been laid out yet has no area; X rejects an empty window */
        if (visible && node->splitter_rect.width > 0 && node->splitter_rect.height > 0)
        {
            XMoveResizeWindow (dpy, node->splitter, node->splitter_rect.x, node->splitter_rect.y,
                               node->splitter_rect.width, node->splitter_rect.height);
            splitterDrawIfNeeded (node, redraw);
            XMapWindow (dpy, node->splitter);
        }
        else
        {
            XUnmapWindow (dpy, node->splitter);
        }
    }
    g_list_free (splits);
}

void
tabbingUpdateVisibility (ScreenInfo *screen_info)
{
    GList *d;

    for (d = docks; d; d = d->next)
    {
        if (((TabDock *) d->data)->screen_info == screen_info)
        {
            dockUpdateSplitters (d->data, FALSE);
        }
    }
    tabbingRestack (screen_info);
}

/* redraws the titlebar that shows this window's tab */
void
tabbingRedraw (Client *c)
{
    if (c->tab_node && c->tab_node->current != c)
    {
        frameQueueDraw (c->tab_node->current, TRUE);
    }
}

/* sizes and places everything in a dock */
static void
tabbingApply (TabDock *dock, gboolean redraw)
{
    GList *panels = NULL;
    GList *l, *m;
    gint min_width, min_height;

    nodeMinSize (dock->root, &min_width, &min_height);
    dock->rect.width = MAX (dock->rect.width, min_width);
    dock->rect.height = MAX (dock->rect.height, min_height);
    nodeLayout (dock->root, dock->rect);

    /* so that the windows and splitters of the dock change together, without tearing */
    myDisplayGrabServer (dock->screen_info->display_info);
    nodePanels (dock->root, &panels);
    for (l = panels; l; l = l->next)
    {
        TabNode *panel = l->data;

        for (m = panel->clients; m; m = m->next)
        {
            placeClient (m->data, panel->rect, redraw);
        }
    }
    g_list_free (panels);

    dockUpdateSplitters (dock, redraw);
    tabbingRestack (dock->screen_info);
    myDisplayUngrabServer (dock->screen_info->display_info);
}

/* ------------------------------------------------------------------ tabs */

/*
 * A tab behind the shown one is not unmapped: an unmapped window loses its contents,
 * and showing it again would flash an empty window until the application has
 * repainted. It stays mapped right under the shown tab instead, invisible (fully
 * transparent when compositing, and covered otherwise), and is "not visible" as far
 * as the rest of the window manager goes.
 */
static void
hideClient (Client *c)
{
    if (!FLAG_TEST (c->xfwm_flags, XFWM_FLAG_VISIBLE))
    {
        return;
    }
    FLAG_UNSET (c->xfwm_flags, XFWM_FLAG_VISIBLE);
    FLAG_SET (c->xfwm_flags, XFWM_FLAG_TAB_MAPPED);
    clientSetOpacity (c, c->opacity, OPACITY_TAB, OPACITY_TAB);
    clientSetNetState (c);
}

/* keeps the hidden tabs of every panel directly beneath the shown one */
void
tabbingKeepTabsTogether (ScreenInfo *screen_info)
{
    GList *d, *p, *l, *panels;

    for (d = docks; d; d = d->next)
    {
        TabDock *dock = d->data;

        if (dock->screen_info != screen_info)
        {
            continue;
        }
        panels = NULL;
        nodePanels (dock->root, &panels);
        for (p = panels; p; p = p->next)
        {
            TabNode *panel = p->data;

            for (l = panel->clients; l; l = l->next)
            {
                Client *tab = l->data;
                GList *current;

                if (tab == panel->current || !FLAG_TEST (tab->xfwm_flags, XFWM_FLAG_TAB_MAPPED))
                {
                    continue;
                }
                screen_info->windows_stack = g_list_remove (screen_info->windows_stack, tab);
                current = g_list_find (screen_info->windows_stack, panel->current);
                screen_info->windows_stack = g_list_insert_before (screen_info->windows_stack, current, tab);
            }
        }
        g_list_free (panels);
    }
}

/* moves "c" to just above "below" in the stack, without raising it any further */
static void
stackAbove (Client *c, Client *below)
{
    ScreenInfo *screen_info = c->screen_info;
    GList *link;

    screen_info->windows_stack = g_list_remove (screen_info->windows_stack, c);
    link = g_list_find (screen_info->windows_stack, below);
    screen_info->windows_stack = g_list_insert_before (screen_info->windows_stack,
                                                       link ? link->next : NULL, c);
    screen_info->last_raise = NULL;
    clientApplyStackList (screen_info);
    clientSetNetClientList (screen_info, screen_info->display_info->atoms[NET_CLIENT_LIST_STACKING],
                            screen_info->windows_stack);
}

/* shows the tab of this window */
void
tabbingMakeCurrent (Client *c)
{
    TabNode *panel = c->tab_node;
    ScreenInfo *screen_info = c->screen_info;
    Client *old;

    if (!panel || panel->current == c)
    {
        return;
    }
    old = panel->current;
    panel->current = c;

    myDisplayErrorTrapPush (screen_info->display_info);
    placeClient (c, panel->rect, TRUE);
    if (FLAG_TEST (old->xfwm_flags, XFWM_FLAG_VISIBLE))
    {
        /* with the right tabs drawn, bring the new one in front of the old one */
        frameDraw (c, TRUE);
        stackAbove (c, old);
        clientShow (c, FALSE);
        if (old == clientGetFocus () || old == clientGetFocusOrPending ())
        {
            clientSetFocus (screen_info, c, myDisplayGetCurrentTime (screen_info->display_info),
                            FOCUS_IGNORE_MODAL | FOCUS_FORCE);
        }
        hideClient (old);
    }
    /* the window that the workspace should give the focus back to */
    if (FLAG_TEST (old->xfwm_flags, XFWM_FLAG_FOCUS))
    {
        FLAG_UNSET (old->xfwm_flags, XFWM_FLAG_FOCUS);
        FLAG_SET (c->xfwm_flags, XFWM_FLAG_FOCUS);
    }
    frameDraw (c, TRUE);
    myDisplayErrorTrapPopIgnored (screen_info->display_info);
}

static void
focusAndRaise (Client *c, guint32 timestamp)
{
    clientSetFocus (c->screen_info, c, timestamp, NO_FOCUS_FLAG);
    clientRaise (c, None);
}

void
tabbingCycle (Client *c, gint direction, guint32 timestamp)
{
    TabNode *panel = c->tab_node;
    gint count, index;
    Client *next;

    if (!panel)
    {
        return;
    }
    count = g_list_length (panel->clients);
    index = g_list_index (panel->clients, panel->current);
    next = g_list_nth_data (panel->clients, (index + direction + count) % count);
    if (next != c)
    {
        tabbingMakeCurrent (next);
        focusAndRaise (next, timestamp);
    }
}

/* the window whose tab is at "x" in the titlebar of "c" */
Client *
tabbingTabAt (Client *c, gint x)
{
    TabNode *panel = c->tab_node;
    gint count, width, index;

    if (!tabbingIsTabbed (c))
    {
        return c;
    }
    width = panel->tab_x1 - panel->tab_x0;
    if (x < panel->tab_x0 || x >= panel->tab_x1 || width < 1)
    {
        return c;
    }
    count = g_list_length (panel->clients);
    index = CLAMP ((x - panel->tab_x0) * count / width, 0, count - 1);

    return g_list_nth_data (panel->clients, index);
}

/* ------------------------------------------------------------------ keeping a dock together */

/* the other windows of the dock; NULL if the window is on its own; free with g_list_free() */
static GList *
otherMembers (Client *c)
{
    GList *members;

    if (!c->tab_node)
    {
        return NULL;
    }
    members = dockClients (c->tab_node->dock);

    return g_list_remove (members, c);
}

void
tabbingIconify (Client *c, guint ws)
{
    GList *others, *l;

    if (iconifying || !c->tab_node)
    {
        return;
    }
    iconifying = TRUE;
    others = otherMembers (c);
    for (l = others; l; l = l->next)
    {
        Client *m = l->data;
        if (!FLAG_TEST (m->flags, CLIENT_FLAG_ICONIFIED))
        {
            clientWithdraw (m, ws, TRUE);
        }
    }
    g_list_free (others);
    iconifying = FALSE;
}

void
tabbingDeiconify (Client *c)
{
    GList *others, *l;

    if (deiconifying || !c->tab_node)
    {
        return;
    }
    deiconifying = TRUE;
    /* restoring a window brings its tab to the front */
    tabbingMakeCurrent (c);
    others = otherMembers (c);
    for (l = others; l; l = l->next)
    {
        Client *m = l->data;
        if (FLAG_TEST (m->flags, CLIENT_FLAG_ICONIFIED))
        {
            clientShow (m, TRUE);
        }
    }
    g_list_free (others);
    deiconifying = FALSE;
}

void
tabbingSetWorkspace (Client *c, guint ws, gboolean manage_mapping)
{
    GList *others, *l;

    if (moving_workspace || !c->tab_node)
    {
        return;
    }
    moving_workspace = TRUE;
    others = otherMembers (c);
    for (l = others; l; l = l->next)
    {
        clientSetWorkspace (l->data, ws, manage_mapping);
    }
    g_list_free (others);
    moving_workspace = FALSE;
}

void
tabbingStick (Client *c, gboolean stick)
{
    GList *others, *l;

    if (sticking || !c->tab_node)
    {
        return;
    }
    sticking = TRUE;
    others = otherMembers (c);
    for (l = others; l; l = l->next)
    {
        if (stick)
        {
            clientStick (l->data, TRUE);
        }
        else
        {
            clientUnstick (l->data, TRUE);
        }
    }
    g_list_free (others);
    sticking = FALSE;
}

void
tabbingSetLayer (Client *c, guint layer)
{
    GList *others, *l;

    if (layering || !c->tab_node)
    {
        return;
    }
    layering = TRUE;
    others = otherMembers (c);
    for (l = others; l; l = l->next)
    {
        Client *m = l->data;
        m->flags &= ~(CLIENT_FLAG_ABOVE | CLIENT_FLAG_BELOW);
        m->flags |= c->flags & (CLIENT_FLAG_ABOVE | CLIENT_FLAG_BELOW);
        clientSetLayer (m, layer);
        clientSetNetState (m);
    }
    g_list_free (others);
    layering = FALSE;
}

/* raising a window raises the other panels of its dock right below it */
void
tabbingRaise (Client *c, Window wsibling)
{
    GList *currents, *l;

    if (raising || !c->tab_node)
    {
        return;
    }
    raising = TRUE;
    currents = dockCurrents (c->tab_node->dock);
    for (l = currents; l; l = l->next)
    {
        if (l->data != c)
        {
            c->screen_info->last_raise = NULL;
            clientRaise (l->data, wsibling);
        }
    }
    g_list_free (currents);
    raising = FALSE;
}

void
tabbingLower (Client *c, Window wsibling)
{
    GList *currents, *l;

    if (lowering || !c->tab_node)
    {
        return;
    }
    lowering = TRUE;
    currents = dockCurrents (c->tab_node->dock);
    for (l = currents; l; l = l->next)
    {
        if (l->data != c)
        {
            clientLower (l->data, wsibling);
        }
    }
    g_list_free (currents);
    lowering = FALSE;
}

/* maximizing a window maximizes its whole dock */
gboolean
tabbingToggleMaximized (Client *c, gint cx, gint cy, int mode)
{
    GdkRectangle monitor;
    TabDock *dock;

    if (!c->tab_node || !FLAG_TEST (mode, CLIENT_FLAG_MAXIMIZED))
    {
        return FALSE;
    }
    dock = c->tab_node->dock;

    if (dock->maximized)
    {
        dock->rect = dock->restore;
    }
    else
    {
        dock->restore = dock->rect;
        myScreenFindMonitorAtPoint (c->screen_info, cx, cy, &monitor);
        dock->rect = clientMaxSpaceForGeometry (c, monitor);
    }
    dock->maximized = !dock->maximized;
    tabbingApply (dock, TRUE);

    return TRUE;
}

/* ------------------------------------------------------------------ geometry changes */

/*
 * Between these two calls, changes to the geometry of "c" are the user's, and the
 * dock follows them: with no edges it moves, otherwise those edges are resized.
 */
void
tabbingBeginUserOp (Client *c, guint edges)
{
    user_op_client = c;
    user_op_edges = edges;
}

void
tabbingEndUserOp (void)
{
    user_op_client = NULL;
    user_op_edges = 0;
}

/*
 * Resizes a dock so that the given edges of a panel end up where "wanted" has them.
 * The whole dock is scaled and every split keeps its ratio, so all the panels
 * change in proportion; the opposite edges of the dock stay where they are.
 */
static void
dockResizePanel (TabNode *panel, guint edges, GdkRectangle wanted)
{
    TabDock *dock = panel->dock;
    gint min_width, min_height;
    guint pass;

    nodeMinSize (dock->root, &min_width, &min_height);

    /* the layout is not linear in the size of the dock, so home in on the wanted edges */
    for (pass = 0; pass < 6; pass++)
    {
        GdkRectangle old = dock->rect;
        gdouble s;

        if (edges & TAB_EDGE_LEFT)
        {
            gint right = dock->rect.x + dock->rect.width;

            if (right > panel->rect.x)
            {
                s = (gdouble) (right - wanted.x) / (right - panel->rect.x);
                dock->rect.width = MAX ((gint) (dock->rect.width * s + 0.5), min_width);
                dock->rect.x = right - dock->rect.width;
            }
        }
        else if (edges & TAB_EDGE_RIGHT)
        {
            gint edge = panel->rect.x + panel->rect.width - dock->rect.x;

            if (edge > 0)
            {
                s = (gdouble) (wanted.x + wanted.width - dock->rect.x) / edge;
                dock->rect.width = MAX ((gint) (dock->rect.width * s + 0.5), min_width);
            }
        }
        if (edges & TAB_EDGE_TOP)
        {
            gint bottom = dock->rect.y + dock->rect.height;

            if (bottom > panel->rect.y)
            {
                s = (gdouble) (bottom - wanted.y) / (bottom - panel->rect.y);
                dock->rect.height = MAX ((gint) (dock->rect.height * s + 0.5), min_height);
                dock->rect.y = bottom - dock->rect.height;
            }
        }
        else if (edges & TAB_EDGE_BOTTOM)
        {
            gint edge = panel->rect.y + panel->rect.height - dock->rect.y;

            if (edge > 0)
            {
                s = (gdouble) (wanted.y + wanted.height - dock->rect.y) / edge;
                dock->rect.height = MAX ((gint) (dock->rect.height * s + 0.5), min_height);
            }
        }
        nodeLayout (dock->root, dock->rect);
        if (dock->rect.x == old.x && dock->rect.y == old.y &&
            dock->rect.width == old.width && dock->rect.height == old.height)
        {
            break;
        }
    }
}

static gboolean
layoutIdle (gpointer data)
{
    GList *d;

    layout_idle_id = 0;
    for (d = docks; d; d = d->next)
    {
        tabbingApply (d->data, FALSE);
    }

    return FALSE;
}

void
tabbingQueueLayout (ScreenInfo *screen_info)
{
    if (docks && !layout_idle_id)
    {
        layout_idle_id = g_idle_add (layoutIdle, NULL);
    }
}

/* called after a window was configured by anybody but us */
void
tabbingConfigured (Client *c)
{
    TabNode *panel = c->tab_node;
    GdkRectangle frame;
    TabDock *dock;

    if (!panel || applying || FLAG_TEST (c->flags, CLIENT_FLAG_FULLSCREEN))
    {
        return;
    }

    frame.x = frameX (c);
    frame.y = frameY (c);
    frame.width = frameWidth (c);
    frame.height = frameHeight (c);
    if (frame.x == panel->rect.x && frame.y == panel->rect.y &&
        frame.width == panel->rect.width && frame.height == panel->rect.height)
    {
        return;
    }

    if (user_op_client != c || panel->current != c)
    {
        /* only the user moves docked windows: put it back */
        tabbingQueueLayout (c->screen_info);
        return;
    }

    dock = panel->dock;
    if (user_op_edges)
    {
        dockResizePanel (panel, user_op_edges, frame);
    }
    else
    {
        dock->rect.x += frame.x - panel->rect.x;
        dock->rect.y += frame.y - panel->rect.y;
    }
    dock->maximized = FALSE;
    tabbingApply (dock, FALSE);
}

/* screen or panel sizes changed */
void
tabbingWorkareaChanged (ScreenInfo *screen_info)
{
    GList *d;

    for (d = docks; d; d = d->next)
    {
        TabDock *dock = d->data;
        GdkRectangle monitor, area;
        GList *currents;
        Client *c;

        if (dock->screen_info != screen_info)
        {
            continue;
        }
        currents = dockCurrents (dock);
        c = currents->data;
        g_list_free (currents);

        myScreenFindMonitorAtPoint (screen_info, dock->rect.x + dock->rect.width / 2,
                                    dock->rect.y + dock->rect.height / 2, &monitor);
        area = clientMaxSpaceForGeometry (c, monitor);
        if (dock->maximized)
        {
            dock->rect = area;
        }
        else if (dock->rect.x >= monitor.x + monitor.width || dock->rect.x + dock->rect.width <= monitor.x ||
                 dock->rect.y >= monitor.y + monitor.height || dock->rect.y + dock->rect.height <= monitor.y)
        {
            /* it was left outside of the screen */
            dock->rect.x = area.x;
            dock->rect.y = area.y;
        }
    }
    tabbingQueueLayout (screen_info);
}

void
tabbingThemeChanged (ScreenInfo *screen_info)
{
    GList *d;

    for (d = docks; d; d = d->next)
    {
        if (((TabDock *) d->data)->screen_info == screen_info)
        {
            tabbingApply (d->data, TRUE);
        }
    }
}

/* ------------------------------------------------------------------ joining and leaving */

static TabNode *
panelNew (TabDock *dock, Client *c)
{
    TabNode *panel = g_new0 (TabNode, 1);

    panel->dock = dock;
    panel->clients = g_list_append (NULL, c);
    panel->current = c;
    c->tab_node = panel;

    return panel;
}

static void
nodeFree (TabNode *node)
{
    if (node->splitter != None)
    {
        XDestroyWindow (myScreenGetXDisplay (node->dock->screen_info), node->splitter);
    }
    g_list_free (node->clients);
    g_free (node);
}

static void
frameGeometry (Client *c, GdkRectangle *rect)
{
    rect->x = frameX (c);
    rect->y = frameY (c);
    rect->width = frameWidth (c);
    rect->height = frameHeight (c);
}

/* makes a window an ordinary, resizable one, before it goes into a dock */
static void
prepareForDock (Client *c)
{
    if (FLAG_TEST (c->flags, CLIENT_FLAG_SHADED))
    {
        clientUnshade (c);
    }
    if (c->tile_mode != TILE_NONE)
    {
        clientUntile (c);
    }
    if (FLAG_TEST (c->flags, CLIENT_FLAG_MAXIMIZED))
    {
        clientRemoveMaximizeFlag (c);
        setNetFrameExtents (c->screen_info->display_info, c->window,
                            frameTop (c), frameLeft (c), frameRight (c), frameBottom (c));
    }
    FLAG_UNSET (c->flags, CLIENT_FLAG_RESTORE_SIZE_POS);
}

/* the size a window goes back to when it leaves its dock again */
static void
rememberFloatingSize (Client *c)
{
    if (FLAG_TEST (c->flags, CLIENT_FLAG_MAXIMIZED) || c->tile_mode != TILE_NONE)
    {
        c->float_width = c->saved_geometry.width;
        c->float_height = c->saved_geometry.height;
    }
    else
    {
        c->float_width = c->width;
        c->float_height = c->height;
    }
}

/* the dock of "target", which is made if the window is on its own */
static TabNode *
ensureDock (Client *target)
{
    gboolean maximized;
    GdkRectangle rect;
    TabDock *dock;

    if (target->tab_node)
    {
        return target->tab_node;
    }

    rememberFloatingSize (target);
    maximized = FLAG_TEST_ALL (target->flags, CLIENT_FLAG_MAXIMIZED);
    frameGeometry (target, &rect);

    dock = g_new0 (TabDock, 1);
    dock->screen_info = target->screen_info;
    dock->maximized = maximized;
    dock->restore = rect;
    dock->rect = rect;
    if (maximized)
    {
        dock->restore.x = target->saved_geometry.x - frameDecorationLeft (target->screen_info);
        dock->restore.y = target->saved_geometry.y - frameDecorationTop (target->screen_info);
        dock->restore.width = target->saved_geometry.width + frameDecorationLeft (target->screen_info)
                              + frameDecorationRight (target->screen_info);
        dock->restore.height = target->saved_geometry.height + frameDecorationTop (target->screen_info)
                               + frameDecorationBottom (target->screen_info);
    }

    applying++;
    prepareForDock (target);
    applying--;

    dock->root = panelNew (dock, target);
    dock->root->rect = dock->rect;
    docks = g_list_append (docks, dock);

    return target->tab_node;
}

/* takes a window out of its panel, removing the panel if it is left empty */
static void
leavePanel (Client *c)
{
    TabNode *panel = c->tab_node;
    TabDock *dock = panel->dock;
    TabNode *split, *sibling;

    if (panel->current == c && panel->clients->next)
    {
        gint index = g_list_index (panel->clients, c);
        tabbingMakeCurrent (g_list_nth_data (panel->clients, index > 0 ? index - 1 : 1));
    }
    panel->clients = g_list_remove (panel->clients, c);
    c->tab_node = NULL;
    if (panel->clients)
    {
        return;
    }

    split = panel->parent;
    if (!split)
    {
        docks = g_list_remove (docks, dock);
        nodeFree (panel);
        g_free (dock);
        return;
    }

    /* the other half of the split takes its place */
    sibling = split->child[split->child[0] == panel ? 1 : 0];
    sibling->parent = split->parent;
    if (split->parent)
    {
        split->parent->child[split->parent->child[0] == split ? 0 : 1] = sibling;
    }
    else
    {
        dock->root = sibling;
    }
    nodeFree (panel);
    nodeFree (split);
}

/* a window that was behind its old panel's new tab is shown again */
static void
showAgain (Client *c)
{
    if (!FLAG_TEST (c->xfwm_flags, XFWM_FLAG_VISIBLE) && !FLAG_TEST (c->flags, CLIENT_FLAG_ICONIFIED))
    {
        clientShow (c, FALSE);
    }
}

static TabDock *
dockOf (Client *c)
{
    return c->tab_node ? c->tab_node->dock : NULL;
}

/*
 * Lays out a dock that has lost or gained windows. A dock that is down to one
 * window is dissolved, and that window is an ordinary one again.
 */
static void
dockTidy (TabDock *dock)
{
    Client *c;

    if (!g_list_find (docks, dock))
    {
        return;
    }
    if (!nodeIsPanel (dock->root) || dock->root->clients->next)
    {
        tabbingApply (dock, TRUE);
        return;
    }

    c = dock->root->current;
    if (dock->maximized)
    {
        GdkRectangle restore = dock->restore;

        c->tab_node = NULL;
        docks = g_list_remove (docks, dock);
        nodeFree (dock->root);
        g_free (dock);

        /* hand the maximized state over to the window */
        placeClient (c, restore, TRUE);
        clientToggleMaximized (c, CLIENT_FLAG_MAXIMIZED, TRUE);
    }
    else
    {
        placeClient (c, dock->rect, FALSE);
        c->tab_node = NULL;
        docks = g_list_remove (docks, dock);
        nodeFree (dock->root);
        g_free (dock);
    }
    frameQueueDraw (c, TRUE);
}

/* called before a window that is closing or withdrawing gives up the focus */
void
tabbingClientLeaving (Client *c)
{
    TabNode *panel = c->tab_node;
    GList *currents, *l;

    if (!panel || panel->current != c)
    {
        return;
    }
    if (panel->clients->next)
    {
        gint index = g_list_index (panel->clients, c);
        /* switching tabs moves the focus along */
        tabbingMakeCurrent (g_list_nth_data (panel->clients, index > 0 ? index - 1 : 1));
        return;
    }

    /* a closing panel passes the focus to another panel of its dock */
    if (c != clientGetFocus () && c != clientGetFocusOrPending ())
    {
        return;
    }
    currents = dockCurrents (panel->dock);
    for (l = currents; l; l = l->next)
    {
        Client *other = l->data;
        if (other != c && FLAG_TEST (other->xfwm_flags, XFWM_FLAG_VISIBLE))
        {
            clientSetFocus (c->screen_info, other, myDisplayGetCurrentTime (c->screen_info->display_info),
                            FOCUS_IGNORE_MODAL | FOCUS_FORCE);
            break;
        }
    }
    g_list_free (currents);
}

void
tabbingRemoveClient (Client *c)
{
    DisplayInfo *display_info = c->screen_info->display_info;
    TabDock *dock = dockOf (c);

    if (user_op_client == c)
    {
        tabbingEndUserOp ();
    }
    if (!dock)
    {
        return;
    }
    myDisplayErrorTrapPush (display_info);
    leavePanel (c);
    dockTidy (dock);
    myDisplayErrorTrapPopIgnored (display_info);
}

/* the window manager is going: forget the docks, the windows get mapped again as they are unframed */
void
tabbingShutdown (ScreenInfo *screen_info)
{
    GList *d, *next;

    for (d = docks; d; d = next)
    {
        TabDock *dock = d->data;
        GList *panels = NULL;
        GList *splits = NULL;
        GList *l, *m;

        next = d->next;
        if (dock->screen_info != screen_info)
        {
            continue;
        }
        nodePanels (dock->root, &panels);
        nodeSplits (dock->root, &splits);
        for (l = panels; l; l = l->next)
        {
            for (m = ((TabNode *) l->data)->clients; m; m = m->next)
            {
                ((Client *) m->data)->tab_node = NULL;
            }
        }
        /* the list of all nodes, so that none is looked at after it is freed */
        panels = g_list_concat (panels, g_list_copy (splits));
        for (l = panels; l; l = l->next)
        {
            nodeFree (l->data);
        }
        g_list_free (panels);
        g_list_free (splits);
        docks = g_list_delete_link (docks, d);
        g_free (dock);
    }
    if (!docks && layout_idle_id)
    {
        g_source_remove (layout_idle_id);
        layout_idle_id = 0;
    }
}

/* gives a window that joins a dock the workspace and the layer of the dock */
static void
matchDock (Client *c, Client *target)
{
    c->win_layer = target->win_layer;
    c->flags &= ~(CLIENT_FLAG_ABOVE | CLIENT_FLAG_BELOW | CLIENT_FLAG_STICKY);
    c->flags |= target->flags & (CLIENT_FLAG_ABOVE | CLIENT_FLAG_BELOW | CLIENT_FLAG_STICKY);
    clientSetWorkspaceSingle (c, target->win_workspace);
    if (FLAG_TEST (c->flags, CLIENT_FLAG_STICKY))
    {
        setHint (c->screen_info->display_info, c->window, NET_WM_DESKTOP, (unsigned long) ALL_WORKSPACES);
    }
    else
    {
        setHint (c->screen_info->display_info, c->window, NET_WM_DESKTOP, (unsigned long) c->win_workspace);
    }
    clientSetNetState (c);
}

/* carries out a drop on "target" */
static void
dockDrop (Client *c, Client *target, const TabDrop *drop)
{
    TabDock *source = dockOf (c);
    TabNode *panel;

    if (drop->zone == DROP_TAB && target->tab_node && target->tab_node == c->tab_node)
    {
        /* reorder the tabs */
        panel = c->tab_node;
        panel->clients = g_list_remove (panel->clients, c);
        panel->clients = g_list_insert (panel->clients, c, drop->index);
        frameDraw (panel->current, TRUE);
        return;
    }

    panel = ensureDock (target);

    if (source)
    {
        /* the target's panel stays, even if this empties and removes other nodes */
        leavePanel (c);
    }
    else
    {
        rememberFloatingSize (c);
    }
    applying++;
    prepareForDock (c);
    applying--;
    matchDock (c, panel->current);

    if (drop->zone == DROP_TAB)
    {
        Client *old = panel->current;

        panel->clients = g_list_insert (panel->clients, c, drop->index);
        c->tab_node = panel;
        panel->current = old;
        tabbingMakeCurrent (c);
    }
    else
    {
        TabNode *split = g_new0 (TabNode, 1);
        gboolean first = (drop->zone == DROP_LEFT || drop->zone == DROP_TOP);

        split->dock = panel->dock;
        split->side_by_side = (drop->zone == DROP_LEFT || drop->zone == DROP_RIGHT);
        split->ratio = 0.5;
        split->parent = panel->parent;
        if (panel->parent)
        {
            panel->parent->child[panel->parent->child[0] == panel ? 0 : 1] = split;
        }
        else
        {
            panel->dock->root = split;
        }
        split->child[first ? 0 : 1] = panelNew (panel->dock, c);
        split->child[first ? 1 : 0] = panel;
        split->child[0]->parent = split;
        split->child[1]->parent = split;
        splitterCreate (split);
    }

    tabbingApply (panel->dock, TRUE);
    /* only now that everything has its place: it may have been behind its old panel's new tab */
    showAgain (c);
    if (source && source != panel->dock)
    {
        dockTidy (source);
    }
}

/* takes a window out of its dock and puts it where the pointer is */
static void
dockFloat (Client *c, gint x, gint y)
{
    TabDock *source = dockOf (c);
    GdkRectangle rect;

    if (source)
    {
        leavePanel (c);
        rect.width = c->float_width + frameLeft (c) + frameRight (c);
        rect.height = c->float_height + frameTop (c) + frameBottom (c);
    }
    else
    {
        if (FLAG_TEST (c->flags, CLIENT_FLAG_MAXIMIZED) || c->tile_mode != TILE_NONE)
        {
            rememberFloatingSize (c);
            prepareForDock (c);
        }
        else
        {
            rememberFloatingSize (c);
        }
        rect.width = c->float_width + frameLeft (c) + frameRight (c);
        rect.height = c->float_height + frameTop (c) + frameBottom (c);
    }
    /* the pointer ends up in the titlebar */
    rect.x = x - rect.width / 2;
    rect.y = y - frameTop (c) / 2;

    placeClient (c, rect, TRUE);
    showAgain (c);
    if (source)
    {
        dockTidy (source);
    }
}

/* ------------------------------------------------------------------ dragging a tab */

static gboolean
isDockable (Client *c)
{
    return (c->type == WINDOW_NORMAL &&
            FLAG_TEST_ALL (c->xfwm_flags, XFWM_FLAG_HAS_BORDER | XFWM_FLAG_HAS_MOVE |
                                          XFWM_FLAG_HAS_RESIZE | XFWM_FLAG_IS_RESIZABLE) &&
            !FLAG_TEST (c->flags, CLIENT_FLAG_FULLSCREEN) &&
            !clientIsTransientOrModal (c) &&
            CLIENT_HAS_FRAME (c));
}

static gboolean
rectContains (const GdkRectangle *rect, gint x, gint y)
{
    return (x >= rect->x && x < rect->x + rect->width && y >= rect->y && y < rect->y + rect->height);
}

/* a drop on the titlebar of "target": between which tabs? */
static void
locateInTitle (Client *c, Client *target, const GdkRectangle *frame, gint x, TabDrop *drop)
{
    TabNode *panel = target->tab_node;
    gint x0, x1, count, index, own, edge;

    count = panel ? (gint) g_list_length (panel->clients) : 1;
    own = (panel && panel == c->tab_node) ? g_list_index (panel->clients, c) : -1;
    if (target == c && own < 0)
    {
        return;
    }

    if (panel && count > 1)
    {
        x0 = frame->x + panel->tab_x0;
        x1 = frame->x + panel->tab_x1;
    }
    else
    {
        x0 = frame->x;
        x1 = frame->x + frame->width;
    }
    if (x1 <= x0)
    {
        return;
    }

    /* the position between tabs that is nearest to the pointer */
    index = CLAMP (((x - x0) * count * 2 / (x1 - x0) + 1) / 2, 0, count);
    if (own >= 0 && (index == own || index == own + 1))
    {
        return;
    }

    edge = x0 + (x1 - x0) * index / count;
    drop->zone = DROP_TAB;
    drop->target = target->window;
    drop->index = (own >= 0 && index > own) ? index - 1 : index;
    drop->bar = TRUE;
    drop->indicator.x = CLAMP (edge - INDICATOR_LINE / 2 - 1, frame->x, frame->x + frame->width - INDICATOR_LINE - 1);
    drop->indicator.y = frame->y;
    drop->indicator.width = INDICATOR_LINE + 1;
    drop->indicator.height = frameTop (target);
}

/* a drop on the body of "target": split it, or add a tab to it */
static void
locateInBody (Client *c, Client *target, const GdkRectangle *frame, gint x, gint y, TabDrop *drop)
{
    gboolean own = (target == c || (target->tab_node && target->tab_node == c->tab_node));
    GdkRectangle body = *frame;
    GdkRectangle shown;
    gdouble fx, fy, best;
    DropZone zone;

    /* a panel's only window can't be split off from its own panel */
    if (own && (!c->tab_node || !c->tab_node->clients->next))
    {
        return;
    }

    body.y += frameTop (target);
    body.height -= frameTop (target);
    fx = (gdouble) (x - body.x) / MAX (body.width, 1);
    fy = (gdouble) (y - body.y) / MAX (body.height, 1);

    zone = DROP_TAB;
    best = SPLIT_EDGE;
    if (fx < best)
    {
        best = fx;
        zone = DROP_LEFT;
    }
    if (1 - fx < best)
    {
        best = 1 - fx;
        zone = DROP_RIGHT;
    }
    if (fy < best)
    {
        best = fy;
        zone = DROP_TOP;
    }
    if (1 - fy < best)
    {
        zone = DROP_BOTTOM;
    }

    /* the new panel takes half of the whole window, titlebar included */
    shown = (zone == DROP_TAB) ? body : *frame;
    switch (zone)
    {
        case DROP_LEFT:
            shown.width = frame->width / 2;
            break;
        case DROP_RIGHT:
            shown.x += frame->width / 2;
            shown.width -= frame->width / 2;
            break;
        case DROP_TOP:
            shown.height = frame->height / 2;
            break;
        case DROP_BOTTOM:
            shown.y += frame->height / 2;
            shown.height -= frame->height / 2;
            break;
        default:
            /* the middle of the window's own panel: nothing to do */
            if (own)
            {
                return;
            }
            break;
    }

    drop->zone = zone;
    drop->target = target->window;
    drop->index = target->tab_node ? (gint) g_list_length (target->tab_node->clients) : 1;
    drop->bar = FALSE;
    drop->indicator = shown;
}

/* works out what dropping the window at the given point would do */
static void
tabbingLocate (Client *c, gint x, gint y, TabDrop *drop)
{
    ScreenInfo *screen_info = c->screen_info;
    GdkRectangle frame;
    GList *l, *d;

    drop->zone = DROP_NONE;
    drop->target = None;

    /* from the top of the stack down */
    for (l = g_list_last (screen_info->windows_stack); l; l = l->prev)
    {
        Client *target = l->data;

        if (!FLAG_TEST (target->xfwm_flags, XFWM_FLAG_VISIBLE))
        {
            continue;
        }
        frame.x = frameExtentX (target);
        frame.y = frameExtentY (target);
        frame.width = frameExtentWidth (target);
        frame.height = frameExtentHeight (target);
        if (!rectContains (&frame, x, y))
        {
            continue;
        }

        if (target->type & WINDOW_DESKTOP)
        {
            break;
        }
        if (target->type & WINDOW_DOCK)
        {
            return;
        }
        if (!isDockable (target))
        {
            drop->zone = DROP_FLOAT;
            return;
        }
        /* a drag over its own tab stands for the window that is shown there */
        frameGeometry (target, &frame);
        if (y < frame.y + frameTop (target))
        {
            locateInTitle (c, target, &frame, x, drop);
        }
        else
        {
            locateInBody (c, target, &frame, x, y, drop);
        }
        return;
    }

    /* a splitter has nothing below it that counts */
    for (d = docks; d; d = d->next)
    {
        TabDock *dock = d->data;
        GList *splits = NULL;
        GList *s;
        gboolean on_splitter = FALSE;

        if (!dockIsVisible (dock))
        {
            continue;
        }
        nodeSplits (dock->root, &splits);
        for (s = splits; s; s = s->next)
        {
            on_splitter |= rectContains (&((TabNode *) s->data)->splitter_rect, x, y);
        }
        g_list_free (splits);
        if (on_splitter)
        {
            return;
        }
    }

    /* the desktop */
    drop->zone = DROP_FLOAT;
}

static Indicator *
indicatorCreate (ScreenInfo *screen_info)
{
    Display *dpy = myScreenGetXDisplay (screen_info);
    Indicator *indicator = g_new0 (Indicator, 1);
    XSetWindowAttributes attributes;
    XVisualInfo info;
    XRectangle empty = { 0, 0, 0, 0 };

    indicator->screen_info = screen_info;
    if (compositorIsActive (screen_info) && XMatchVisualInfo (dpy, screen_info->screen, 32, TrueColor, &info))
    {
        indicator->argb = TRUE;
        indicator->visual = info.visual;
        indicator->depth = info.depth;
        indicator->colormap = XCreateColormap (dpy, screen_info->xroot, info.visual, AllocNone);
    }
    else
    {
        indicator->visual = screen_info->visual;
        indicator->depth = screen_info->depth;
        indicator->colormap = screen_info->cmap;
    }

    attributes.override_redirect = True;
    attributes.colormap = indicator->colormap;
    attributes.background_pixel = 0;
    attributes.border_pixel = 0;
    indicator->xwindow = XCreateWindow (dpy, screen_info->xroot, -10, -10, 1, 1, 0, indicator->depth,
                                        InputOutput, indicator->visual,
                                        CWOverrideRedirect | CWColormap | CWBackPixel | CWBorderPixel,
                                        &attributes);
    /* the pointer goes through it */
    if (screen_info->display_info->have_shape)
    {
        XShapeCombineRectangles (dpy, indicator->xwindow, ShapeInput, 0, 0, &empty, 1, ShapeSet, Unsorted);
    }

    return indicator;
}

static void
indicatorHide (Indicator *indicator)
{
    if (indicator->mapped)
    {
        XUnmapWindow (myScreenGetXDisplay (indicator->screen_info), indicator->xwindow);
        indicator->mapped = FALSE;
    }
}

/* a rectangle over where the window would go, or a bar between two tabs */
static void
indicatorShow (Indicator *indicator, const GdkRectangle *rect, gboolean bar)
{
    ScreenInfo *screen_info = indicator->screen_info;
    Display *dpy = myScreenGetXDisplay (screen_info);
    cairo_surface_t *surface;
    cairo_t *cr;
    Pixmap pixmap;
    GdkRGBA color;
    gint w = MAX (rect->width, 1);
    gint h = MAX (rect->height, 1);

    if (!getUIStyleColor (myScreenGetGtkWidget (screen_info), "bg", "selected", &color))
    {
        gdk_rgba_parse (&color, "#3584e4");
    }

    XMoveResizeWindow (dpy, indicator->xwindow, rect->x, rect->y, w, h);

    /* without compositing there is no translucency: leave the middle of the rectangle out */
    if (!indicator->argb && screen_info->display_info->have_shape)
    {
        XRectangle parts[4];

        if (!bar && w > 2 * INDICATOR_LINE && h > 2 * INDICATOR_LINE)
        {
            parts[0] = (XRectangle) { 0, 0, w, INDICATOR_LINE };
            parts[1] = (XRectangle) { 0, h - INDICATOR_LINE, w, INDICATOR_LINE };
            parts[2] = (XRectangle) { 0, 0, INDICATOR_LINE, h };
            parts[3] = (XRectangle) { w - INDICATOR_LINE, 0, INDICATOR_LINE, h };
            XShapeCombineRectangles (dpy, indicator->xwindow, ShapeBounding, 0, 0, parts, 4, ShapeSet, Unsorted);
        }
        else
        {
            parts[0] = (XRectangle) { 0, 0, w, h };
            XShapeCombineRectangles (dpy, indicator->xwindow, ShapeBounding, 0, 0, parts, 1, ShapeSet, Unsorted);
        }
    }

    pixmap = XCreatePixmap (dpy, indicator->xwindow, w, h, indicator->depth);
    surface = cairo_xlib_surface_create (dpy, pixmap, indicator->visual, w, h);
    cr = cairo_create (surface);
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba (cr, color.red, color.green, color.blue, (indicator->argb && !bar) ? 0.25 : 1.0);
    cairo_paint (cr);
    if (!bar)
    {
        cairo_set_source_rgba (cr, color.red, color.green, color.blue, 1.0);
        cairo_set_line_width (cr, INDICATOR_LINE);
        cairo_rectangle (cr, INDICATOR_LINE / 2.0, INDICATOR_LINE / 2.0, w - INDICATOR_LINE, h - INDICATOR_LINE);
        cairo_stroke (cr);
    }
    cairo_destroy (cr);
    cairo_surface_destroy (surface);

    XSetWindowBackgroundPixmap (dpy, indicator->xwindow, pixmap);
    XClearWindow (dpy, indicator->xwindow);
    XFreePixmap (dpy, pixmap);
    XMapRaised (dpy, indicator->xwindow);
    indicator->mapped = TRUE;
}

static void
indicatorDestroy (Indicator *indicator)
{
    Display *dpy = myScreenGetXDisplay (indicator->screen_info);

    XDestroyWindow (dpy, indicator->xwindow);
    if (indicator->argb)
    {
        XFreeColormap (dpy, indicator->colormap);
    }
    g_free (indicator);
}

static gboolean
isCancelKey (ScreenInfo *screen_info, XfwmEventKey *event)
{
    return (event->keycode == XKeysymToKeycode (myScreenGetXDisplay (screen_info), XK_Escape) ||
            event->keycode == screen_info->params->keys[KEY_CANCEL].keycode);
}

static eventFilterStatus
dragEventFilter (XfwmEvent *event, gpointer data)
{
    DragData *drag = data;
    DisplayInfo *display_info = drag->screen_info->display_info;
    Client *c;
    TabDrop drop;

    myDisplayUpdateCurrentTime (display_info, event);
    c = myDisplayGetClientFromWindow (display_info, drag->window, SEARCH_WINDOW);
    if (!c)
    {
        drag->cancelled = TRUE;
        gtk_main_quit ();
        return EVENT_FILTER_CONTINUE;
    }

    if (event->meta.type == XFWM_EVENT_MOTION)
    {
        drag->x = event->motion.x_root;
        drag->y = event->motion.y_root;
        if (!drag->dragging &&
            ABS (drag->x - drag->x0) < DRAG_THRESHOLD && ABS (drag->y - drag->y0) < DRAG_THRESHOLD)
        {
            return EVENT_FILTER_STOP;
        }
        drag->dragging = TRUE;
        tabbingLocate (c, drag->x, drag->y, &drop);
        if (drop.zone == DROP_NONE || drop.zone == DROP_FLOAT)
        {
            indicatorHide (drag->indicator);
        }
        else
        {
            indicatorShow (drag->indicator, &drop.indicator, drop.bar);
        }
        return EVENT_FILTER_STOP;
    }
    if (event->meta.type == XFWM_EVENT_BUTTON)
    {
        if (!event->button.pressed && event->button.button == (guint) drag->button)
        {
            drag->x = event->button.x_root;
            drag->y = event->button.y_root;
            gtk_main_quit ();
        }
        return EVENT_FILTER_STOP;
    }
    if (event->meta.type == XFWM_EVENT_KEY)
    {
        if (event->key.pressed && isCancelKey (drag->screen_info, &event->key))
        {
            drag->cancelled = TRUE;
            gtk_main_quit ();
        }
        return EVENT_FILTER_STOP;
    }
    if (event->meta.xevent->type == UnmapNotify && event->meta.window == drag->window)
    {
        drag->cancelled = TRUE;
        gtk_main_quit ();
    }

    return EVENT_FILTER_CONTINUE;
}

/* Ctrl + drag on a titlebar or a tab */
void
tabbingDrag (Client *c, XfwmEventButton *event)
{
    ScreenInfo *screen_info = c->screen_info;
    DisplayInfo *display_info = screen_info->display_info;
    DragData drag;
    TabDrop drop;
    Client *target;
    gboolean keyboard, pointer;

    tabbingMakeCurrent (c);
    if (!(c->type & WINDOW_TYPE_DONT_FOCUS))
    {
        clientSetFocus (screen_info, c, event->time, NO_FOCUS_FLAG);
    }
    clientRaise (c, None);
    if (!isDockable (c) || FLAG_TEST (c->xfwm_flags, XFWM_FLAG_MOVING_RESIZING))
    {
        return;
    }

    drag.screen_info = screen_info;
    drag.window = c->window;
    drag.button = event->button;
    drag.x0 = drag.x = event->x_root;
    drag.y0 = drag.y = event->y_root;
    drag.dragging = FALSE;
    drag.cancelled = FALSE;

    keyboard = myScreenGrabKeyboard (screen_info, KeyPressMask, myDisplayGetCurrentTime (display_info));
    pointer = myScreenGrabPointer (screen_info, FALSE, DRAG_POINTER_EVENT_MASK,
                                   myDisplayGetCursorMove (display_info),
                                   myDisplayGetCurrentTime (display_info));
    if (!keyboard || !pointer)
    {
        myDisplayBeep (display_info);
        myScreenUngrabKeyboard (screen_info, myDisplayGetCurrentTime (display_info));
        myScreenUngrabPointer (screen_info, myDisplayGetCurrentTime (display_info));
        return;
    }

    drag.indicator = indicatorCreate (screen_info);
    eventFilterPush (display_info->xfilter, dragEventFilter, &drag);
    gtk_main ();
    eventFilterPop (display_info->xfilter);
    indicatorDestroy (drag.indicator);

    myScreenUngrabKeyboard (screen_info, myDisplayGetCurrentTime (display_info));
    myScreenUngrabPointer (screen_info, myDisplayGetCurrentTime (display_info));

    /* anything may have been closed during the drag */
    c = myDisplayGetClientFromWindow (display_info, drag.window, SEARCH_WINDOW);
    if (!c || drag.cancelled || !drag.dragging)
    {
        return;
    }

    tabbingLocate (c, drag.x, drag.y, &drop);
    if (drop.zone == DROP_NONE)
    {
        return;
    }
    if (drop.zone == DROP_FLOAT)
    {
        dockFloat (c, drag.x, drag.y);
    }
    else
    {
        target = myDisplayGetClientFromWindow (display_info, drop.target, SEARCH_WINDOW);
        if (!target)
        {
            return;
        }
        if (target == c && c->tab_node)
        {
            /* dropped on its own panel: split it off from one of the other tabs there */
            if (drop.zone != DROP_TAB)
            {
                GList *l;
                for (l = c->tab_node->clients; l; l = l->next)
                {
                    if (l->data != c)
                    {
                        target = l->data;
                        break;
                    }
                }
            }
        }
        dockDrop (c, target, &drop);
    }

    screen_info->last_raise = NULL;
    focusAndRaise (c, myDisplayGetCurrentTime (display_info));
}

/* ------------------------------------------------------------------ dragging a splitter */

static eventFilterStatus
splitterEventFilter (XfwmEvent *event, gpointer data)
{
    SplitterData *passdata = data;
    DisplayInfo *display_info = passdata->screen_info->display_info;
    TabNode *node;

    myDisplayUpdateCurrentTime (display_info, event);
    /* a window closing may take the splitter with it */
    node = nodeFromSplitter (passdata->splitter);
    if (!node)
    {
        gtk_main_quit ();
        return EVENT_FILTER_CONTINUE;
    }

    if (event->meta.type == XFWM_EVENT_MOTION)
    {
        gint available, first;

        while (xfwm_device_check_mask_event (display_info->devices, display_info->dpy,
                                             PointerMotionMask | ButtonMotionMask, event))
        {
            myDisplayUpdateCurrentTime (display_info, event);
        }
        available = (node->side_by_side ? node->rect.width : node->rect.height) - SPLITTER_SIZE;
        first = (node->side_by_side ? event->motion.x_root - node->rect.x : event->motion.y_root - node->rect.y)
                - passdata->offset;
        if (available > 0)
        {
            node->ratio = CLAMP ((gdouble) first / available, 0.0, 1.0);
            node->ratio = (gdouble) nodeFirstSize (node, available) / available;
            tabbingApply (node->dock, FALSE);
        }
        return EVENT_FILTER_STOP;
    }
    if (event->meta.type == XFWM_EVENT_BUTTON)
    {
        if (!event->button.pressed)
        {
            gtk_main_quit ();
        }
        return EVENT_FILTER_STOP;
    }
    if (event->meta.type == XFWM_EVENT_KEY)
    {
        if (event->key.pressed && isCancelKey (passdata->screen_info, &event->key))
        {
            node->ratio = passdata->cancel_ratio;
            tabbingApply (node->dock, FALSE);
            gtk_main_quit ();
        }
        return EVENT_FILTER_STOP;
    }

    return EVENT_FILTER_CONTINUE;
}

gboolean
tabbingSplitterButtonPress (DisplayInfo *display_info, XfwmEventButton *event)
{
    SplitterData passdata;
    ScreenInfo *screen_info;
    TabNode *node;
    GList *currents, *l;
    gboolean keyboard, pointer;

    node = nodeFromSplitter (event->meta.window);
    if (!node)
    {
        return FALSE;
    }
    if (event->button != Button1)
    {
        return TRUE;
    }
    screen_info = node->dock->screen_info;

    /* bring the dock to the front */
    currents = dockCurrents (node->dock);
    l = g_list_find (currents, clientGetFocus ());
    screen_info->last_raise = NULL;
    clientRaise (l ? l->data : currents->data, None);
    g_list_free (currents);

    passdata.screen_info = screen_info;
    passdata.splitter = node->splitter;
    passdata.cancel_ratio = node->ratio;
    passdata.offset = node->side_by_side ? event->x_root - node->splitter_rect.x
                                         : event->y_root - node->splitter_rect.y;

    keyboard = myScreenGrabKeyboard (screen_info, KeyPressMask, myDisplayGetCurrentTime (display_info));
    pointer = myScreenGrabPointer (screen_info, FALSE, DRAG_POINTER_EVENT_MASK,
                                   myDisplayGetCursorResize (display_info,
                                       CORNER_COUNT + (node->side_by_side ? SIDE_LEFT : SIDE_TOP)),
                                   myDisplayGetCurrentTime (display_info));
    if (keyboard && pointer)
    {
        eventFilterPush (display_info->xfilter, splitterEventFilter, &passdata);
        gtk_main ();
        eventFilterPop (display_info->xfilter);
    }
    myScreenUngrabKeyboard (screen_info, myDisplayGetCurrentTime (display_info));
    myScreenUngrabPointer (screen_info, myDisplayGetCurrentTime (display_info));

    return TRUE;
}

/* ------------------------------------------------------------------ toggling every window */

/* how much of the larger of two windows must be covered for them to share tabs */
#define GROUP_TAB_OVERLAP       0.8

/* a set of windows that is laid out together: their rectangles are those of their frames */
typedef struct
{
    GList *clients;
    GdkRectangle rect;
}
Group;

/* the monitor that has the middle of a rectangle, or the nearest one */
static void
rectMonitor (ScreenInfo *screen_info, const GdkRectangle *rect, GdkRectangle *monitor)
{
    myScreenFindMonitorAtPoint (screen_info, rect->x + rect->width / 2,
                                rect->y + rect->height / 2, monitor);
}

/* whether a window, or the whole of its dock, is on a monitor */
static gboolean
isOnMonitor (Client *c, const GdkRectangle *monitor)
{
    GdkRectangle rect, own;

    if (c->tab_node)
    {
        rect = c->tab_node->dock->rect;
    }
    else
    {
        frameGeometry (c, &rect);
    }
    rectMonitor (c->screen_info, &rect, &own);

    return gdk_rectangle_equal (&own, monitor);
}

/* the monitor of the focused window, or the one with the pointer if there is none */
static void
activeMonitor (ScreenInfo *screen_info, GdkRectangle *monitor)
{
    Client *c = clientGetFocus ();
    GdkRectangle rect;
    gint x = 0, y = 0;

    if (c && c->screen_info == screen_info && (c->tab_node || isDockable (c)))
    {
        if (c->tab_node)
        {
            rect = c->tab_node->dock->rect;
        }
        else
        {
            frameGeometry (c, &rect);
        }
        rectMonitor (screen_info, &rect, monitor);
        return;
    }
    getMouseXY (screen_info, &x, &y);
    myScreenFindMonitorAtPoint (screen_info, x, y, monitor);
}

static gboolean
canGroup (Client *c, guint ws)
{
    return (isDockable (c) && !c->tab_node &&
            FLAG_TEST (c->xfwm_flags, XFWM_FLAG_VISIBLE) &&
            !FLAG_TEST (c->flags, CLIENT_FLAG_ICONIFIED | CLIENT_FLAG_STICKY) &&
            c->win_layer == WIN_LAYER_NORMAL &&
            c->win_workspace == ws);
}

static gint
rectArea (const GdkRectangle *r)
{
    return MAX (r->width, 0) * MAX (r->height, 0);
}

static gboolean
rectsOverlapMostly (const GdkRectangle *a, const GdkRectangle *b)
{
    GdkRectangle both;
    gint larger;

    if (!gdk_rectangle_intersect (a, b, &both))
    {
        return FALSE;
    }
    larger = MAX (rectArea (a), rectArea (b));

    return larger > 0 && rectArea (&both) >= larger * GROUP_TAB_OVERLAP;
}

static void
groupFree (Group *group)
{
    g_list_free (group->clients);
    g_free (group);
}

/* windows that mostly cover each other become the tabs of one panel */
static GList *
groupByOverlap (GList *windows)
{
    GList *groups = NULL;
    GList *l, *g, *next;

    for (l = windows; l; l = l->next)
    {
        Group *group = g_new0 (Group, 1);

        group->clients = g_list_append (NULL, l->data);
        frameGeometry (l->data, &group->rect);
        groups = g_list_append (groups, group);
    }

    /* merge until nothing overlaps any more */
    for (gboolean merged = TRUE; merged;)
    {
        merged = FALSE;
        for (g = groups; g && !merged; g = g->next)
        {
            for (next = g->next; next; next = next->next)
            {
                Group *a = g->data;
                Group *b = next->data;

                if (rectsOverlapMostly (&a->rect, &b->rect))
                {
                    a->clients = g_list_concat (a->clients, b->clients);
                    b->clients = NULL;
                    gdk_rectangle_union (&a->rect, &b->rect, &a->rect);
                    groups = g_list_remove (groups, b);
                    groupFree (b);
                    merged = TRUE;
                    break;
                }
            }
        }
    }

    return groups;
}

static gint
compareByX (gconstpointer a, gconstpointer b)
{
    return ((const Group *) a)->rect.x - ((const Group *) b)->rect.x;
}

static gint
compareByY (gconstpointer a, gconstpointer b)
{
    return ((const Group *) a)->rect.y - ((const Group *) b)->rect.y;
}

/*
 * The best place in a list of groups, sorted along one axis, to cut it in two: the
 * one where the groups on the two sides are the least across each other. Returns
 * the number of groups before the cut, and the room at the cut in "gap", which is
 * negative where they overlap.
 */
static gint
findCut (GList *sorted, gboolean horizontal, gint *gap, gint *position)
{
    gint count = g_list_length (sorted);
    gint *ends = g_new (gint, count);
    gint *starts = g_new (gint, count);
    gint best = 0;
    gint i = 0;

    *position = 0;
    GList *l;

    *gap = G_MININT;
    for (l = sorted; l; l = l->next, i++)
    {
        const GdkRectangle *r = &((Group *) l->data)->rect;

        starts[i] = horizontal ? r->x : r->y;
        ends[i] = starts[i] + (horizontal ? r->width : r->height);
    }
    /* the furthest end of everything before, and the nearest start of everything after */
    for (i = 1; i < count; i++)
    {
        ends[i] = MAX (ends[i], ends[i - 1]);
    }
    for (i = count - 2; i >= 0; i--)
    {
        starts[i] = MIN (starts[i], starts[i + 1]);
    }
    for (i = 0; i < count - 1; i++)
    {
        gint room = starts[i + 1] - ends[i];

        if (room > *gap)
        {
            *gap = room;
            best = i + 1;
            *position = (ends[i] + starts[i + 1]) / 2;
        }
    }
    g_free (ends);
    g_free (starts);

    return best;
}

static void
groupsBounds (GList *groups, GdkRectangle *rect)
{
    GList *l;

    *rect = ((Group *) groups->data)->rect;
    for (l = groups->next; l; l = l->next)
    {
        gdk_rectangle_union (rect, &((Group *) l->data)->rect, rect);
    }
}

/*
 * Builds the tree of a dock from windows where they are: groups that are beside
 * each other are split, with the splitter in the space between them so that every
 * window keeps its edges as far as it can. "cell" is the area the groups are
 * given. Takes over the list and the groups in it.
 */
static TabNode *
buildNode (TabDock *dock, GList *groups, GdkRectangle cell)
{
    GList *sorted, *first = NULL, *second = NULL, *l;
    gint cut, gap_x, gap_y, cut_x, cut_y, pos_x, pos_y, pos, i, size, start;
    gboolean horizontal;
    GdkRectangle all, b0, b1, first_cell, second_cell;
    TabNode *node;

    if (!groups->next)
    {
        Group *group = groups->data;
        TabNode *panel = panelNew (dock, group->clients->data);

        for (l = group->clients->next; l; l = l->next)
        {
            Client *c = l->data;

            panel->clients = g_list_append (panel->clients, c);
            c->tab_node = panel;
        }
        g_list_free (groups);
        groupFree (group);

        return panel;
    }

    /* split where no window is in the way, along the axis with the most room */
    sorted = g_list_sort (g_list_copy (groups), compareByX);
    cut_x = findCut (sorted, TRUE, &gap_x, &pos_x);
    g_list_free (sorted);
    sorted = g_list_sort (g_list_copy (groups), compareByY);
    cut_y = findCut (sorted, FALSE, &gap_y, &pos_y);
    g_list_free (sorted);

    groupsBounds (groups, &all);
    /* the axis along which the windows are the least across each other, for their size */
    if ((gdouble) gap_x / MAX (all.width, 1) >= (gdouble) gap_y / MAX (all.height, 1))
    {
        horizontal = TRUE;
        groups = g_list_sort (groups, compareByX);
        cut = cut_x;
        pos = pos_x;
    }
    else
    {
        horizontal = FALSE;
        groups = g_list_sort (groups, compareByY);
        cut = cut_y;
        pos = pos_y;
    }

    for (l = groups, i = 0; l; l = l->next, i++)
    {
        if (i < cut)
        {
            first = g_list_append (first, l->data);
        }
        else
        {
            second = g_list_append (second, l->data);
        }
    }
    g_list_free (groups);
    groupsBounds (first, &b0);
    groupsBounds (second, &b1);

    /* the splitter goes in the space between the windows, so they keep their edges */
    start = horizontal ? cell.x : cell.y;
    size = horizontal ? cell.width : cell.height;
    first_cell = second_cell = cell;
    if (horizontal)
    {
        first_cell.width = CLAMP (pos - SPLITTER_SIZE / 2 - start, 1, MAX (size - SPLITTER_SIZE - 1, 1));
        second_cell.x = cell.x + first_cell.width + SPLITTER_SIZE;
        second_cell.width = MAX (cell.width - first_cell.width - SPLITTER_SIZE, 1);
    }
    else
    {
        first_cell.height = CLAMP (pos - SPLITTER_SIZE / 2 - start, 1, MAX (size - SPLITTER_SIZE - 1, 1));
        second_cell.y = cell.y + first_cell.height + SPLITTER_SIZE;
        second_cell.height = MAX (cell.height - first_cell.height - SPLITTER_SIZE, 1);
    }

    node = g_new0 (TabNode, 1);
    node->dock = dock;
    node->side_by_side = horizontal;
    node->ratio = (gdouble) (horizontal ? first_cell.width : first_cell.height) /
                  MAX (size - SPLITTER_SIZE, 1);
    node->child[0] = buildNode (dock, first, first_cell);
    node->child[1] = buildNode (dock, second, second_cell);
    node->child[0]->parent = node;
    node->child[1]->parent = node;
    splitterCreate (node);

    return node;
}

/* puts every window of the workspace on a monitor that can be in one dock, where they are now */
static void
groupWorkspace (ScreenInfo *screen_info, const GdkRectangle *monitor)
{
    guint ws = screen_info->current_ws;
    Client *focus = clientGetFocus ();
    GList *windows = NULL, *groups, *panels = NULL, *l, *m;
    TabDock *dock;
    Client *c;
    guint i;

    for (c = screen_info->clients, i = 0; i < screen_info->client_count; c = c->next, i++)
    {
        if (canGroup (c, ws) && isOnMonitor (c, monitor))
        {
            windows = g_list_append (windows, c);
        }
    }
    if (!windows || !windows->next)
    {
        g_list_free (windows);
        return;
    }

    applying++;
    for (l = windows; l; l = l->next)
    {
        rememberFloatingSize (l->data);
        prepareForDock (l->data);
    }
    applying--;

    /* the tabs of a panel go left to right in the order the windows were opened */
    groups = groupByOverlap (windows);
    g_list_free (windows);

    dock = g_new0 (TabDock, 1);
    dock->screen_info = screen_info;
    groupsBounds (groups, &dock->rect);
    /* a window that hangs over the edge must not take the dock onto the next monitor */
    gdk_rectangle_intersect (&dock->rect, monitor, &dock->rect);
    dock->restore = dock->rect;
    dock->root = buildNode (dock, groups, dock->rect);
    nodeLayout (dock->root, dock->rect);
    docks = g_list_append (docks, dock);

    /* the window on top of each panel is the one that is shown */
    nodePanels (dock->root, &panels);
    for (l = panels; l; l = l->next)
    {
        TabNode *panel = l->data;
        gint top = -1;

        for (m = panel->clients; m; m = m->next)
        {
            gint level = (m->data == focus) ? G_MAXINT : g_list_index (screen_info->windows_stack, m->data);

            if (level > top)
            {
                top = level;
                panel->current = m->data;
            }
        }
        for (m = panel->clients; m; m = m->next)
        {
            if (m->data != panel->current)
            {
                hideClient (m->data);
            }
        }
    }
    g_list_free (panels);

    tabbingApply (dock, TRUE);
}

/* puts every window of the workspace on a monitor that is in a dock back on its own, where it is now */
static void
splitWorkspace (ScreenInfo *screen_info, const GdkRectangle *monitor)
{
    guint ws = screen_info->current_ws;
    GList *members = NULL, *rects = NULL, *l, *r;
    Client *c;
    guint i;

    for (c = screen_info->clients, i = 0; i < screen_info->client_count; c = c->next, i++)
    {
        if (c->tab_node && (c->win_workspace == ws || FLAG_TEST (c->flags, CLIENT_FLAG_STICKY)) &&
            isOnMonitor (c, monitor))
        {
            GdkRectangle *rect = g_new (GdkRectangle, 1);

            *rect = c->tab_node->rect;
            members = g_list_append (members, c);
            rects = g_list_append (rects, rect);
        }
    }

    for (l = members, r = rects; l; l = l->next, r = r->next)
    {
        c = l->data;
        /* the dock goes by itself when its last window leaves */
        leavePanel (c);
        placeClient (c, *(GdkRectangle *) r->data, TRUE);
        showAgain (c);
    }
    g_list_free (members);
    g_list_free_full (rects, g_free);
}

/*
 * Groups the windows of the current workspace on the active monitor, or splits
 * them if some are grouped already. The other monitors are left alone.
 */
void
tabbingToggleSplit (ScreenInfo *screen_info)
{
    Client *c;
    guint i;
    gboolean grouped = FALSE;
    GdkRectangle monitor;

    activeMonitor (screen_info, &monitor);
    for (c = screen_info->clients, i = 0; i < screen_info->client_count; c = c->next, i++)
    {
        if (c->tab_node && (c->win_workspace == screen_info->current_ws ||
                            FLAG_TEST (c->flags, CLIENT_FLAG_STICKY)) &&
            isOnMonitor (c, &monitor))
        {
            grouped = TRUE;
            break;
        }
    }

    myDisplayErrorTrapPush (screen_info->display_info);
    if (grouped)
    {
        splitWorkspace (screen_info, &monitor);
    }
    else
    {
        groupWorkspace (screen_info, &monitor);
    }
    myDisplayErrorTrapPopIgnored (screen_info->display_info);
}

/* ------------------------------------------------------------------ centering */

#define CENTER_FRACTION         0.8

/* puts a window, or its whole dock, in the middle of the screen with 80% of its width and height */
void
tabbingCenterWindow (Client *c)
{
    GdkRectangle monitor, space, rect;
    TabDock *dock = dockOf (c);

    if (!dock && !isDockable (c))
    {
        return;
    }
    myScreenFindMonitorAtPoint (c->screen_info, frameX (c) + frameWidth (c) / 2,
                                frameY (c) + frameHeight (c) / 2, &monitor);
    space = clientMaxSpaceForGeometry (c, monitor);
    rect.width = (gint) (space.width * CENTER_FRACTION);
    rect.height = (gint) (space.height * CENTER_FRACTION);
    rect.x = space.x + (space.width - rect.width) / 2;
    rect.y = space.y + (space.height - rect.height) / 2;

    if (dock)
    {
        dock->maximized = FALSE;
        dock->rect = rect;
        tabbingApply (dock, TRUE);
        return;
    }

    applying++;
    prepareForDock (c);
    applying--;
    placeClient (c, rect, TRUE);
}
