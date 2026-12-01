[![License](https://img.shields.io/badge/License-GPL%20v2-blue.svg)](https://gitlab.xfce.org/xfce/xfwm4/COPYING)

xfwm4
====================

xfwm is the window manager for Xfce 

## Window tabs and split panels (local change on top of 4.20.0)

**Ctrl + drag** a window by its titlebar (or drag one of its tabs):

* onto another window's titlebar: they share that window's place as tabs; a bar
  shows where the tab goes. The same drag reorders tabs.
* onto the left, right, top or bottom part (30%) of a window's body: the two are
  split, with a splitter between them. A rectangle shows the new half. Panels can
  be split again and again.
* onto the middle of a window's body: add it to that panel's tabs.
* onto the desktop: take it out of its group; it floats at its old size.

Escape cancels. Click a tab to show it, or turn the mouse wheel over the tabs.
Dragging the titlebar without Ctrl moves the whole group. Drag a splitter to
resize panels; dragging an outer border resizes the group (only the panels along
that border change). Minimize, maximize, workspace, sticky, above/below and
raising apply to the whole group. Closing a window closes only that tab; a group
down to one window is an ordinary window again.

Limits:

* Only normal, resizable windows with an xfwm4 titlebar can be grouped. Apps that
  draw their own titlebar (client-side decorations, e.g. many GNOME apps) and
  dialogs can't.
* Docked windows can't be shaded, edge-tiled or "filled", and their own requests
  to move or resize are ignored.
* The layout is not saved: after restarting xfwm4 or logging in again the windows
  are separate (all of them visible).
* New windows are not added to a group automatically.

The code is in `src/tabbing.c`; the tabs are drawn by `frameDrawTabs()` in
`src/frame.c`.

----

### Homepage

[xfwm4 documentation](https://docs.xfce.org/xfce/xfwm4/start)

### Changelog

See [NEWS](https://gitlab.xfce.org/xfce/xfwm4/-/blob/master/NEWS) for details on changes and fixes made in the current release.

### Source Code Repository

[xfwm4 source code](https://gitlab.xfce.org/xfce/xfwm4)

### Download A Release Tarball

[xfwm4 archive](https://archive.xfce.org/src/xfce/xfwm4)
    or
[xfwm4 tags](https://gitlab.xfce.org/xfce/xfwm4/-/tags)
### Installation

From source: 

    % cd xfwm4
    % ./autogen.sh
    % make
    % make install

From release tarball:

    % tar xf xfwm4-<version>.tar.bz2
    % cd xfwm4-<version>
    % ./configure
    % make
    % make install

### Reporting Bugs

Visit the [reporting bugs](https://docs.xfce.org/xfce/xfwm4/bugs) page to view currently open bug reports and instructions on reporting new bugs or submitting bugfixes.
