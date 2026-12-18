/*
 * calmwm - the calm window manager
 *
 * Copyright (c) 2004 Marius Aamodt Eriksen <marius@monkey.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 * $OpenBSD$
 */

#include <sys/types.h>
#include "queue.h"

#include <err.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "calmwm.h"

static void			 client_apply_geom(struct client_ctx *);
static void			 client_class_hint(struct client_ctx *);
static int			 client_geom_overlap(struct geom *, struct geom *);
static int			 client_has_above(struct screen_ctx *);
static struct client_ctx	*client_highest_normal(struct screen_ctx *);
static struct client_ctx	*client_lowest_above(struct screen_ctx *);
static void			 client_ignore_transients(struct client_ctx *);
static void			 client_publish_visibility(struct client_ctx *, int,
				     const xcb_get_property_cookie_t *);
static void			 client_read_transient(struct client_ctx *);
static void			 client_placement(struct client_ctx *, int);
static void			 client_mwm_hints(struct client_ctx *);

struct client_ctx *
client_init(Window win, struct screen_ctx *sc)
{
	struct client_ctx	*cc;
	XWindowAttributes	 wattr;
	int			 mapped, scanning = (sc != NULL), had_hidden;
	int			 urgent_hint;
	long			 state;

	if (win == None)
		return NULL;
	if (!XGetWindowAttributes(X_Dpy, win, &wattr))
		return NULL;

	if (sc == NULL) {
		if ((sc = screen_find(wattr.root)) == NULL)
			return NULL;
		mapped = 1;
	} else {
		if (wattr.override_redirect || wattr.map_state != IsViewable)
			return NULL;
		mapped = wattr.map_state != IsUnmapped;
	}

	XGrabServer(X_Dpy);

	cc = xmalloc(sizeof(*cc));
	cc->sc = sc;
	cc->win = win;
	cc->name = NULL;
	cc->label = NULL;
	cc->gc = NULL;
	cc->res_class = NULL;
	cc->res_name = NULL;
	cc->flags = 0;
	cc->stackingorder = 0;
	cc->initial_state = 0;
	TAILQ_INIT(&cc->nameq);
	SIMPLEQ_INIT(&cc->unmapq);

	cc->geom.x = wattr.x;
	cc->geom.y = wattr.y;
	cc->geom.w = wattr.width;
	cc->geom.h = wattr.height;
	cc->colormap = wattr.colormap;
	cc->bwidth = Conf.bwidth;

	client_set_name(cc);
	conf_client(cc);

	client_wm_hints(cc);
	urgent_hint = cc->flags & CLIENT_URGENCY;
	client_class_hint(cc);
	client_wm_protocols(cc);
	client_get_sizehints(cc);
	client_read_transient(cc);
	client_mwm_hints(cc);

	if (cc->flags & CLIENT_IGNORE)
		cc->bwidth = 0;
	cc->obwidth = cc->bwidth;
	cc->ptr.x = cc->geom.w / 2;
	cc->ptr.y = cc->geom.h / 2;
	cc->ptr_anchor = (struct geom){0};

	if (wattr.map_state != IsViewable) {
		client_placement(cc, wattr.border_width);
		client_apply_geom(cc);
		if (cc->initial_state)
			xu_set_wm_state(cc->win, cc->initial_state);
	}

	XSelectInput(X_Dpy, cc->win,
	    EnterWindowMask | PropertyChangeMask | KeyReleaseMask);

	XAddToSaveSet(X_Dpy, cc->win);

	TAILQ_INSERT_TAIL(&sc->clientq, cc, entry);
	TAILQ_INSERT_TAIL(&sc->mapq, cc, map_entry);
	sc->clients_dirty = 1;

	had_hidden = xu_ewmh_restore_net_wm_state(cc);

	xu_get_wm_state(cc->win, &state);
	if (state == IconicState && !(cc->flags & CLIENT_IGNORE)) {
		if (wattr.map_state == IsUnmapped)
			client_publish_visibility(cc, 0, NULL);
		else
			client_hide(cc);
	} else {
		/* Publish initial hints and discard stale states. */
		if (had_hidden || urgent_hint ||
		    (cc->flags & (CLIENT_ABOVE | CLIENT_IGNORE)))
			xu_ewmh_set_net_wm_state(cc);
		if (scanning)
			client_map(cc);
		else
			client_show(cc);
	}

	/* On restart, report the content origin after applying the new border. */
	if (scanning) {
		if (cc->flags & CLIENT_HIDDEN)
			client_draw_border(cc);
		client_config(cc);
	}

	if (mapped) {
		if (cc->gc) {
			group_movetogroup(cc, cc->gc->num);
			goto out;
		}
		if (group_restore(cc))
			goto out;
		if (group_autogroup(cc))
			goto out;
		if (Conf.stickygroups)
			group_assign(sc->group_active, cc);
		else
			group_assign(NULL, cc);
	}
out:
	if (cc->flags & CLIENT_IGNORE)
		client_ignore_transients(cc);
	XSync(X_Dpy, False);
	XUngrabServer(X_Dpy);

	return cc;
}

struct client_ctx *
client_current(struct screen_ctx *sc)
{
	struct screen_ctx	*_sc;
	struct client_ctx	*cc;

	if (sc) {
		TAILQ_FOREACH(cc, &sc->clientq, entry) {
			if (cc->flags & CLIENT_ACTIVE)
				return cc;
		}
	} else {
		TAILQ_FOREACH(_sc, &Screenq, entry) {
			TAILQ_FOREACH(cc, &_sc->clientq, entry) {
				if (cc->flags & CLIENT_ACTIVE)
					return cc;
			}
		}
	}
	return NULL;
}

struct client_ctx *
client_find(Window win)
{
	struct screen_ctx	*sc;
	struct client_ctx	*cc;

	TAILQ_FOREACH(sc, &Screenq, entry) {
		TAILQ_FOREACH(cc, &sc->clientq, entry) {
			if (cc->win == win)
				return cc;
		}
	}
	return NULL;
}

struct client_ctx *
client_next(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	struct client_ctx	*newcc;

	return(((newcc = TAILQ_NEXT(cc, entry)) != NULL) ?
	    newcc : TAILQ_FIRST(&sc->clientq));
}

struct client_ctx *
client_prev(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	struct client_ctx	*newcc;

	return(((newcc = TAILQ_PREV(cc, client_q, entry)) != NULL) ?
	    newcc : TAILQ_LAST(&sc->clientq, client_q));
}

static void
client_drop_focus(struct client_ctx *cc)
{
	if (!(cc->flags & CLIENT_ACTIVE))
		return;

	cc->flags &= ~CLIENT_ACTIVE;
	cc->sc->focus_pending = 1;
	xu_ewmh_net_active_window(cc->sc, None);
}

void
client_remove(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	struct unmap_request	*req;
	struct winname		*wn;

	TAILQ_REMOVE(&sc->clientq, cc, entry);
	TAILQ_REMOVE(&sc->mapq, cc, map_entry);
	sc->clients_dirty = 1;
	if (sc->pointer_client == cc->win)
		sc->pointer_client = None;
	client_drop_focus(cc);

	while ((req = SIMPLEQ_FIRST(&cc->unmapq)) != NULL) {
		SIMPLEQ_REMOVE_HEAD(&cc->unmapq, entry);
		free(req);
	}
	while ((wn = TAILQ_FIRST(&cc->nameq)) != NULL) {
		TAILQ_REMOVE(&cc->nameq, wn, entry);
		free(wn->name);
		free(wn);
	}

	free(cc->name);
	free(cc->label);
	free(cc->res_class);
	free(cc->res_name);
	free(cc);
}

static Bool
client_active_notify(Display *dpy, XEvent *ev, XPointer arg)
{
	return ev->type == PropertyNotify &&
	    ev->xproperty.atom == ewmh[_NET_ACTIVE_WINDOW] &&
	    ev->xproperty.serial == *(unsigned long *)arg;
}

int
client_can_focus(struct client_ctx *cc)
{
	if (cc->flags & CLIENT_HIDDEN)
		return 0;
	/* A false InputHint with WM_TAKE_FOCUS means globally active. */
	return !(cc->flags & CLIENT_NOINPUT) ||
	    (cc->flags & CLIENT_WM_TAKE_FOCUS);
}

/* An active client can lose its input eligibility after adoption. */
static void
client_recheck_focus(struct client_ctx *cc)
{
	struct client_ctx	*ci;

	if (!(cc->flags & CLIENT_ACTIVE) || client_can_focus(cc))
		return;

	TAILQ_FOREACH(ci, &cc->sc->clientq, entry) {
		if (!(ci->flags & CLIENT_IGNORE) &&
		    client_set_active(ci, CurrentTime))
			return;
	}
	cc->flags &= ~CLIENT_ACTIVE;
	client_draw_border(cc);
	xu_ewmh_net_active_window(cc->sc, None);
	XSetInputFocus(X_Dpy, cc->sc->rootwin, RevertToPointerRoot, CurrentTime);
}

static void
client_set_urgency(struct client_ctx *cc, int urgent)
{
	if (cc->flags & CLIENT_ACTIVE)
		urgent = 0;
	if (!!(cc->flags & CLIENT_URGENCY) == urgent)
		return;

	if (urgent)
		cc->flags |= CLIENT_URGENCY;
	else
		cc->flags &= ~CLIENT_URGENCY;
	client_draw_border(cc);
	xu_ewmh_set_net_wm_state(cc);
}

int
client_set_active(struct client_ctx *cc, Time time)
{
	struct screen_ctx	*sc = cc->sc;
	struct client_ctx	*oldcc;
	unsigned long		 serial;
	XEvent			 ev;

	if (!client_can_focus(cc))
		return 0;

	XInstallColormap(X_Dpy, cc->colormap);

	serial = XNextRequest(X_Dpy);
	xu_ewmh_net_active_window(sc, cc->win);
	if (time == CurrentTime && (cc->flags & CLIENT_WM_TAKE_FOCUS)) {
		/* ICCCM requires a server timestamp, even for an untimed request. */
		XIfEvent(X_Dpy, &ev, client_active_notify, (XPointer)&serial);
		time = ev.xproperty.time;
	}
	if (!(cc->flags & CLIENT_NOINPUT)) {
		XSetInputFocus(X_Dpy, cc->win,
		    RevertToPointerRoot, time);
	}
	if (cc->flags & CLIENT_WM_TAKE_FOCUS)
		xu_send_clientmsg(cc->win, cwmh[WM_TAKE_FOCUS], time);

	/* The X input focus is shared by all screens on the display. */
	if ((oldcc = client_current(NULL)) != NULL) {
		if (oldcc->sc != sc) {
			oldcc->sc->pointer_client = None;
			xu_ewmh_net_active_window(oldcc->sc, None);
		}
		oldcc->flags &= ~CLIENT_ACTIVE;
		client_draw_border(oldcc);
	}

	/* If we're in the middle of cycling, don't change the order. */
	if (!sc->cycling)
		client_mtf(cc);

	cc->flags |= CLIENT_ACTIVE;
	if (cc->flags & CLIENT_URGENCY)
		client_set_urgency(cc, 0);
	else
		client_draw_border(cc);
	conf_grab_mouse(cc->win);
	return 1;
}

void
client_focus(struct client_ctx *cc)
{
	unsigned long	serial;

	if (!(cc->flags & CLIENT_IGNORE))
		client_ptr_warp(cc);

	/* A crossing queued by the raise or warp must not undo the selection. */
	serial = XNextRequest(X_Dpy);
	/* Input queued before the last focus change has a stale timestamp. */
	if (client_set_active(cc, CurrentTime))
		cc->sc->focus_serial = serial;
}

void
client_toggle_freeze(struct client_ctx *cc)
{
	if (cc->flags & (CLIENT_FULLSCREEN | CLIENT_IGNORE))
		return;

	cc->flags ^= CLIENT_FREEZE;
	xu_ewmh_set_net_wm_state(cc);
}

void
client_toggle_skip_pager(struct client_ctx *cc)
{
	cc->flags ^= CLIENT_SKIP_PAGER;
	xu_ewmh_set_net_wm_state(cc);
}

void
client_toggle_skip_taskbar(struct client_ctx *cc)
{
	cc->flags ^= CLIENT_SKIP_TASKBAR;
	xu_ewmh_set_net_wm_state(cc);
}

void
client_toggle_sticky(struct client_ctx *cc)
{
	if (cc->flags & CLIENT_IGNORE)
		return;

	cc->flags ^= CLIENT_STICKY;
	xu_ewmh_set_net_wm_state(cc);
}

/* Refit a maximized axis if the work area changed while fullscreen. */
static void
client_refit_axis(struct client_ctx *cc)
{
	struct geom	area;
	int		axis = cc->flags & CLIENT_MAXFLAGS;

	if (axis != CLIENT_HMAXIMIZED && axis != CLIENT_VMAXIMIZED)
		return;
	area = screen_area(cc->sc, cc->geom.x + cc->geom.w / 2,
	    cc->geom.y + cc->geom.h / 2, 1);
	if (axis == CLIENT_HMAXIMIZED)
		cc->geom.w = MAX(1, area.w - 2LL * cc->bwidth);
	else
		cc->geom.h = MAX(1, area.h - 2LL * cc->bwidth);
}

void
client_toggle_above(struct client_ctx *cc)
{
	/* Change only this window's layer, even if it covers an open dialog. */
	cc->flags ^= CLIENT_ABOVE;

	if (!(cc->flags & CLIENT_HIDDEN))
		client_raise(cc);

	xu_ewmh_set_net_wm_state(cc);
}

static void
client_resize_state(struct client_ctx *cc, int follow)
{
	client_resize(cc, 0);
	xu_ewmh_set_net_wm_state(cc);
	client_ptr_restore(cc, follow);
}

void
client_toggle_fullscreen(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	struct geom		 area;
	int			 follow;

	if (cc->flags & CLIENT_IGNORE)
		return;

	if ((cc->flags & CLIENT_FREEZE) &&
	    !(cc->flags & CLIENT_FULLSCREEN))
		return;

	follow = client_ptr_capture(cc);
	if (cc->flags & CLIENT_FULLSCREEN) {
		if ((cc->flags & CLIENT_MAXFLAGS) != CLIENT_MAXIMIZED)
			cc->bwidth = cc->obwidth;
		cc->geom = cc->fullgeom;
		cc->flags &= ~(CLIENT_FULLSCREEN | CLIENT_FREEZE);
		client_refit_axis(cc);
		goto resize;
	}

	cc->fullgeom = cc->geom;

	area = screen_area(sc,
	    cc->geom.x + cc->geom.w / 2,
	    cc->geom.y + cc->geom.h / 2, 0);

	cc->bwidth = 0;
	cc->geom = area;
	cc->flags |= (CLIENT_FULLSCREEN | CLIENT_FREEZE);

resize:
	client_resize_state(cc, follow);
}

void
client_toggle_maximize(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	struct geom		 area;
	int			 follow;

	if (cc->flags & CLIENT_IGNORE)
		return;

	if (cc->flags & CLIENT_FREEZE)
		return;

	follow = client_ptr_capture(cc);
	if ((cc->flags & CLIENT_MAXFLAGS) == CLIENT_MAXIMIZED) {
		cc->bwidth = cc->obwidth;
		cc->geom = cc->savegeom;
		cc->flags &= ~CLIENT_MAXIMIZED;
		goto resize;
	}

	if (!(cc->flags & CLIENT_VMAXIMIZED)) {
		cc->savegeom.h = cc->geom.h;
		cc->savegeom.y = cc->geom.y;
	}

	if (!(cc->flags & CLIENT_HMAXIMIZED)) {
		cc->savegeom.w = cc->geom.w;
		cc->savegeom.x = cc->geom.x;
	}

	area = screen_area(sc,
	    cc->geom.x + cc->geom.w / 2,
	    cc->geom.y + cc->geom.h / 2, 1);

	cc->bwidth = 0;
	cc->geom.x = area.x;
	cc->geom.y = area.y;
	cc->geom.w = area.w - (cc->bwidth * 2);
	cc->geom.h = area.h - (cc->bwidth * 2);
	cc->flags |= CLIENT_MAXIMIZED;

resize:
	client_resize_state(cc, follow);
}

void
client_toggle_vmaximize(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	struct geom		 area;
	int			 follow;

	if (cc->flags & CLIENT_IGNORE)
		return;

	if (cc->flags & CLIENT_FREEZE)
		return;

	follow = client_ptr_capture(cc);
	area = screen_area(sc,
	    cc->geom.x + cc->geom.w / 2,
	    cc->geom.y + cc->geom.h / 2, 1);

	if (cc->flags & CLIENT_VMAXIMIZED) {
		cc->geom.y = cc->savegeom.y;
		cc->geom.h = cc->savegeom.h;
		cc->flags &= ~CLIENT_VMAXIMIZED;
		/* Refit the width as the border returns. */
		if (cc->flags & CLIENT_HMAXIMIZED) {
			cc->bwidth = cc->obwidth;
			cc->geom.w = area.w - (cc->bwidth * 2);
		}
		goto resize;
	}

	cc->savegeom.y = cc->geom.y;
	cc->savegeom.h = cc->geom.h;

	/* The horizontally maximized window may have been moved. */
	if (cc->flags & CLIENT_HMAXIMIZED) {
		cc->bwidth = 0;
		cc->geom.x = area.x;
		cc->geom.w = area.w;
	}
	cc->geom.y = area.y;
	cc->geom.h = area.h - (cc->bwidth * 2);
	cc->flags |= CLIENT_VMAXIMIZED;

resize:
	client_resize_state(cc, follow);
}

void
client_toggle_hmaximize(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	struct geom		 area;
	int			 follow;

	if (cc->flags & CLIENT_IGNORE)
		return;

	if (cc->flags & CLIENT_FREEZE)
		return;

	follow = client_ptr_capture(cc);
	area = screen_area(sc,
	    cc->geom.x + cc->geom.w / 2,
	    cc->geom.y + cc->geom.h / 2, 1);

	if (cc->flags & CLIENT_HMAXIMIZED) {
		cc->geom.x = cc->savegeom.x;
		cc->geom.w = cc->savegeom.w;
		cc->flags &= ~CLIENT_HMAXIMIZED;
		/* Refit the height as the border returns. */
		if (cc->flags & CLIENT_VMAXIMIZED) {
			cc->bwidth = cc->obwidth;
			cc->geom.h = area.h - (cc->bwidth * 2);
		}
		goto resize;
	}

	cc->savegeom.x = cc->geom.x;
	cc->savegeom.w = cc->geom.w;

	/* The vertically maximized window may have been moved. */
	if (cc->flags & CLIENT_VMAXIMIZED) {
		cc->bwidth = 0;
		cc->geom.y = area.y;
		cc->geom.h = area.h;
	}
	cc->geom.x = area.x;
	cc->geom.w = area.w - (cc->bwidth * 2);
	cc->flags |= CLIENT_HMAXIMIZED;

resize:
	client_resize_state(cc, follow);
}

void
client_resize(struct client_ctx *cc, int reset)
{
	if (cc->flags & CLIENT_IGNORE)
		return;
	/* Ordinary resizes need no round trip to update _NET_WM_STATE. */
	if (reset && (cc->flags & (CLIENT_FULLSCREEN | CLIENT_MAXFLAGS))) {
		cc->bwidth = cc->obwidth;
		if (cc->flags & CLIENT_FULLSCREEN)
			cc->flags &= ~(CLIENT_FULLSCREEN | CLIENT_FREEZE);
		cc->flags &= ~CLIENT_MAXIMIZED;
		xu_ewmh_set_net_wm_state(cc);
	}

	client_apply_geom(cc);
}

static void
client_apply_geom(struct client_ctx *cc)
{
	client_draw_border(cc);

	XMoveResizeWindow(X_Dpy, cc->win, cc->geom.x,
	    cc->geom.y, cc->geom.w, cc->geom.h);
	cc->dim.w = (cc->geom.w - cc->hint.basew) / cc->hint.incw;
	cc->dim.h = (cc->geom.h - cc->hint.baseh) / cc->hint.inch;
	client_config(cc);
}

void
client_move(struct client_ctx *cc)
{
	if (cc->flags & CLIENT_IGNORE)
		return;
	XMoveWindow(X_Dpy, cc->win, cc->geom.x, cc->geom.y);
	client_config(cc);
}

static int
client_has_above(struct screen_ctx *sc)
{
	struct client_ctx	*cc;

	TAILQ_FOREACH(cc, &sc->clientq, entry) {
		if ((cc->flags & CLIENT_ABOVE) &&
		    !(cc->flags & CLIENT_HIDDEN))
			return 1;
	}
	return 0;
}

static struct client_ctx *
client_lowest_above(struct screen_ctx *sc)
{
	Window			*wins, w0, w1;
	struct client_ctx	*cc = NULL;
	unsigned int		 nwins, i;

	if (!XQueryTree(X_Dpy, sc->rootwin, &w0, &w1, &wins, &nwins))
		return NULL;

	for (i = 0; i < nwins; i++) {
		if ((cc = client_find(wins[i])) == NULL)
			continue;
		if ((cc->flags & CLIENT_ABOVE) &&
		    !(cc->flags & CLIENT_HIDDEN))
			break;
	}
	XFree(wins);

	return((i < nwins) ? cc : NULL);
}

static struct client_ctx *
client_highest_normal(struct screen_ctx *sc)
{
	Window			*wins, w0, w1;
	struct client_ctx	*cc = NULL;
	unsigned int		 nwins, i;

	if (!XQueryTree(X_Dpy, sc->rootwin, &w0, &w1, &wins, &nwins))
		return NULL;

	for (i = nwins; i > 0; i--) {
		if ((cc = client_find(wins[i - 1])) == NULL)
			continue;
		if (!(cc->flags & (CLIENT_ABOVE | CLIENT_HIDDEN)))
			break;
	}
	XFree(wins);

	return((i > 0) ? cc : NULL);
}

void
client_lower(struct client_ctx *cc)
{
	struct client_ctx	*normal;
	XWindowChanges		 wc;

	cc->sc->stacking_dirty = 1;
	if ((cc->flags & CLIENT_ABOVE) &&
	    (normal = client_highest_normal(cc->sc)) != NULL) {
		wc.sibling = normal->win;
		wc.stack_mode = Above;
		XConfigureWindow(X_Dpy, cc->win, CWSibling | CWStackMode, &wc);
		return;
	}

	XLowerWindow(X_Dpy, cc->win);
}

void
client_raise(struct client_ctx *cc)
{
	struct client_ctx	*above;
	XWindowChanges		 wc;

	cc->sc->stacking_dirty = 1;
	if (cc->flags & CLIENT_ABOVE) {
		XRaiseWindow(X_Dpy, cc->win);
		return;
	}

	if (client_has_above(cc->sc) &&
	    (above = client_lowest_above(cc->sc)) != NULL) {
		wc.sibling = above->win;
		wc.stack_mode = Below;
		XConfigureWindow(X_Dpy, cc->win, CWSibling | CWStackMode, &wc);
		return;
	}

	XRaiseWindow(X_Dpy, cc->win);
}

static int
client_geom_overlap(struct geom *a, struct geom *b)
{
	return(a->x < b->x + b->w && b->x < a->x + a->w &&
	    a->y < b->y + b->h && b->y < a->y + a->h);
}

static int
client_stack_geom(Window win, struct client_ctx *cc, struct geom *g)
{
	XWindowAttributes	 wa;

	if (cc != NULL) {
		if (cc->flags & CLIENT_HIDDEN)
			return 0;
		*g = cc->geom;
		g->w += 2 * cc->bwidth;
		g->h += 2 * cc->bwidth;
	} else {
		/* Only conditional requests need to check unmanaged windows. */
		if (!XGetWindowAttributes(X_Dpy, win, &wa) ||
		    wa.map_state != IsViewable || wa.class == InputOnly)
			return 0;
		g->x = wa.x;
		g->y = wa.y;
		g->w = wa.width + 2 * wa.border_width;
		g->h = wa.height + 2 * wa.border_width;
	}
	return 1;
}

void
client_clamp_stacking(struct client_ctx *cc, unsigned long *mask,
    XWindowChanges *wc)
{
	Window			*wins, w0, w1;
	struct client_ctx	*ci, *sc_ci = NULL, *low = NULL, *high = NULL;
	struct geom		 g, cg;
	unsigned int		 nwins, i;
	int			 above = (cc->flags & CLIENT_ABOVE) != 0;
	int			 sib = (*mask & CWSibling) != 0;
	int			 mode, cond;
	int			 seen = 0, k = 0, p;
	int			 sk = -1, sabove = 0;
	int			 lowk = -1, highk = -1;
	int			 occluded = 0, occludes = 0;

	if (!(*mask & CWStackMode))
		return;
	mode = wc->stack_mode;
	cond = (mode == TopIf || mode == BottomIf || mode == Opposite);

	/* Nothing to clamp if the layer cannot change. */
	if (!above && (mode == BottomIf || (mode == Below && !sib) ||
	    !client_has_above(cc->sc)))
		return;
	if (above && (mode == TopIf || (mode == Above && !sib)))
		return;
	if (cond && (cc->flags & CLIENT_HIDDEN))
		return;

	g.x = wc->x;
	g.y = wc->y;
	g.w = wc->width + 2 * wc->border_width;
	g.h = wc->height + 2 * wc->border_width;

	if (!XQueryTree(X_Dpy, cc->sc->rootwin, &w0, &w1, &wins, &nwins))
		return;
	for (i = 0; i < nwins; i++) {
		if (wins[i] == cc->win) {
			seen = 1;
			continue;
		}
		ci = client_find(wins[i]);
		if (sib && wins[i] == wc->sibling) {
			sk = k;
			sabove = seen;
			sc_ci = ci;
		}
		if (ci != NULL && !(ci->flags & CLIENT_HIDDEN)) {
			if ((ci->flags & CLIENT_ABOVE) && low == NULL) {
				low = ci;
				lowk = k;
			}
			if (!(ci->flags & CLIENT_ABOVE)) {
				high = ci;
				highk = k;
			}
		}
		k++;

		if (!cond || sib)
			continue;
		if (seen) {
			if (occluded || mode == BottomIf)
				continue;
		} else if (occludes || mode == TopIf || !above)
			continue; /* Normal windows can pass BottomIf to X. */

		if (!client_stack_geom(wins[i], ci, &cg))
			continue;

		if (client_geom_overlap(&g, &cg)) {
			if (seen)
				occluded = 1;
			else
				occludes = 1;
		}
	}
	XFree(wins);

	if (sib && sk == -1)
		return;

	if (cond) {
		if ((!above && low == NULL) || (above && high == NULL))
			return;
		if (sib) {
			if (!client_stack_geom(wc->sibling, sc_ci, &cg))
				return;
			if (client_geom_overlap(&g, &cg)) {
				occluded = sabove;
				occludes = !sabove;
			}
		}

		switch (mode) {
		case TopIf:
			mode = occluded ? Above : -1;
			break;
		case BottomIf:
			mode = occludes ? Below : -1;
			break;
		case Opposite:
			if (occluded)
				mode = Above;
			else if (!above) {
				wc->stack_mode = BottomIf;
				return;
			} else
				mode = occludes ? Below : -1;
			break;
		}
		if (mode == -1) {
			*mask &= ~(CWSibling | CWStackMode);
			return;
		}
		*mask &= ~CWSibling;
		wc->stack_mode = mode;
		sib = 0;
	}

	if (sib)
		p = (mode == Above) ? sk + 1 : sk;
	else
		p = (mode == Above) ? k : 0;

	if (!above && low != NULL && lowk < p) {
		wc->sibling = low->win;
		wc->stack_mode = Below;
		*mask |= CWSibling;
	} else if (above && high != NULL && highk >= p) {
		wc->sibling = high->win;
		wc->stack_mode = Above;
		*mask |= CWSibling;
	}
}

void
client_config(struct client_ctx *cc)
{
	XConfigureEvent	 cn;

	(void)memset(&cn, 0, sizeof(cn));
	cn.type = ConfigureNotify;
	cn.event = cc->win;
	cn.window = cc->win;
	/* Report the content rectangle; the border belongs to cwm. */
	cn.x = cc->geom.x + cc->bwidth;
	cn.y = cc->geom.y + cc->bwidth;
	cn.width = cc->geom.w;
	cn.height = cc->geom.h;
	cn.border_width = 0;
	cn.above = None;
	cn.override_redirect = 0;

	XSendEvent(X_Dpy, cc->win, False, StructureNotifyMask, (XEvent *)&cn);
}

/* Project a signed content offset, clipping only the final screen position. */
static int
client_ptr_project(int pos, int oldsize, int size, int origin, int limit)
{
	long long	 scaled;

	scaled = (long long)pos * size;
	scaled = (scaled + (pos < 0 ? -oldsize : oldsize) / 2) / oldsize;
	/* Rounding an interior point must not put it on the far border. */
	if (pos >= 0 && pos < oldsize)
		scaled = MIN(scaled, size - 1);
	return MAX(0, MIN(origin + scaled, limit - 1));
}

int
client_ptr_capture(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	const struct geom	*geom = &cc->geom;
	struct geom		*a = &cc->ptr_anchor;
	Window			 root, win;
	unsigned int		 mask;
	int			 rx, ry, x, y, left, top;

	/* Focus, not the window under the pointer, owns the anchor. */
	if (!(cc->flags & CLIENT_ACTIVE) ||
	    (cc->flags & (CLIENT_HIDDEN | CLIENT_IGNORE)) ||
	    geom->w < 1 || geom->h < 1 ||
	    !XQueryPointer(X_Dpy, sc->rootwin, &root, &win, &rx, &ry,
	    &x, &y, &mask))
		return 0;

	/* Retain the fraction across rounding and temporary screen clipping. */
	left = geom->x + cc->bwidth;
	top = geom->y + cc->bwidth;
	if (!a->w || client_ptr_project(a->x, a->w, geom->w, left,
	    sc->view.w) != x) {
		a->x = x - left;
		a->w = geom->w;
	}
	if (!a->h || client_ptr_project(a->y, a->h, geom->h, top,
	    sc->view.h) != y) {
		a->y = y - top;
		a->h = geom->h;
	}
	return 1;
}

void
client_ptr_restore(struct client_ctx *cc, int follow)
{
	struct screen_ctx	*sc = cc->sc;
	const struct geom	*a = &cc->ptr_anchor;
	int			 x, y;

	if (follow && cc->geom.w > 0 && cc->geom.h > 0) {
		x = client_ptr_project(a->x, a->w, cc->geom.w,
		    cc->geom.x + cc->bwidth, sc->view.w);
		y = client_ptr_project(a->y, a->h, cc->geom.h,
		    cc->geom.y + cc->bwidth, sc->view.h);
		xu_ptr_set(sc->rootwin, x, y);
	}

	/* Suppress crossings only when following the focused client. */
	if (follow) {
		sc->focus_serial = XNextRequest(X_Dpy);
		XNoOp(X_Dpy);
	}
}

void
client_ptr_warp(struct client_ctx *cc)
{
	if (!client_can_focus(cc))
		return;
	/* The client may have shrunk since we saved the pointer. */
	if (!client_inbound(cc, cc->ptr.x, cc->ptr.y)) {
		cc->ptr.x = cc->geom.w / 2;
		cc->ptr.y = cc->geom.h / 2;
	}
	xu_ptr_set(cc->win, cc->ptr.x, cc->ptr.y);
}

void
client_ptr_save(struct client_ctx *cc)
{
	int	 x, y;

	xu_ptr_get(cc->win, &x, &y);
	if (client_inbound(cc, x, y)) {
		cc->ptr.x = x;
		cc->ptr.y = y;
	} else {
		cc->ptr.x = cc->geom.w / 2;
		cc->ptr.y = cc->geom.h / 2;
	}
}

static void
client_unmap(struct client_ctx *cc)
{
	struct unmap_request	*req;

	if (cc->flags & CLIENT_HIDDEN)
		return;
	/* Several hide/show pairs may precede the first UnmapNotify. */
	req = xmalloc(sizeof(*req));
	req->serial = XNextRequest(X_Dpy);
	XUnmapWindow(X_Dpy, cc->win);
	SIMPLEQ_INSERT_TAIL(&cc->unmapq, req, entry);
}

int
client_consume_unmap(struct client_ctx *cc, unsigned long serial)
{
	struct unmap_request	*req;
	int			 match;

	/* Drop older requests that generated no event, allowing for wrap. */
	while ((req = SIMPLEQ_FIRST(&cc->unmapq)) != NULL) {
		if (serial - req->serial > ULONG_MAX / 2)
			break;
		match = (serial == req->serial);
		SIMPLEQ_REMOVE_HEAD(&cc->unmapq, entry);
		free(req);
		if (match)
			return 1;
	}
	return 0;
}

void
client_hide(struct client_ctx *cc)
{
	if (!(cc->flags & CLIENT_IGNORE))
		client_set_visibility(cc, 0, NULL);
}

void
client_map(struct client_ctx *cc)
{
	client_set_visibility(cc, 1, NULL);
}

void
client_set_visibility(struct client_ctx *cc, int visible,
    const xcb_get_property_cookie_t *cookie)
{
	if (visible)
		XMapWindow(X_Dpy, cc->win);
	else
		client_unmap(cc);
	client_publish_visibility(cc, visible, cookie);
}

static void
client_publish_visibility(struct client_ctx *cc, int visible,
    const xcb_get_property_cookie_t *cookie)
{
	int	was_hidden = cc->flags & CLIENT_HIDDEN;

	if (visible) {
		cc->flags &= ~CLIENT_HIDDEN;
	} else {
		cc->flags |= CLIENT_HIDDEN;
		client_drop_focus(cc);
	}

	if (cookie != NULL)
		xu_ewmh_publish_net_wm_state(cc, *cookie);
	else if (was_hidden != (cc->flags & CLIENT_HIDDEN))
		xu_ewmh_set_net_wm_state(cc);
	xu_set_wm_state(cc->win, visible ? NormalState : IconicState);
	if (visible)
		client_draw_border(cc);
}

void
client_show(struct client_ctx *cc)
{
	client_raise(cc);
	client_map(cc);
}

void
client_toggle_urgency(struct client_ctx *cc)
{
	client_set_urgency(cc, !(cc->flags & CLIENT_URGENCY));
}

void
client_draw_border(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;
	unsigned long		 pixel;

	if (cc->flags & CLIENT_ACTIVE)
		switch (cc->flags & CLIENT_HIGHLIGHT) {
		case CLIENT_GROUP:
			pixel = sc->xftcolor[CWM_COLOR_BORDER_GROUP].pixel;
			break;
		case CLIENT_UNGROUP:
			pixel = sc->xftcolor[CWM_COLOR_BORDER_UNGROUP].pixel;
			break;
		default:
			pixel = sc->xftcolor[CWM_COLOR_BORDER_ACTIVE].pixel;
			break;
		}
	else
		pixel = sc->xftcolor[CWM_COLOR_BORDER_INACTIVE].pixel;

	if (cc->flags & CLIENT_URGENCY)
		pixel = sc->xftcolor[CWM_COLOR_BORDER_URGENCY].pixel;

	XSetWindowBorderWidth(X_Dpy, cc->win, (unsigned int)cc->bwidth);
	XSetWindowBorder(X_Dpy, cc->win, pixel | (0xffu << 24));
}

static void
client_class_hint(struct client_ctx *cc)
{
	XClassHint	ch;

	if (XGetClassHint(X_Dpy, cc->win, &ch)) {
		if (ch.res_class) {
			cc->res_class = xstrdup(ch.res_class);
			XFree(ch.res_class);
		}
		if (ch.res_name) {
			cc->res_name = xstrdup(ch.res_name);
			XFree(ch.res_name);
		}
	}
}

void
client_wm_protocols(struct client_ctx *cc)
{
	Atom	*p;
	int	 i, j;

	cc->flags &= ~(CLIENT_WM_DELETE_WINDOW | CLIENT_WM_TAKE_FOCUS);
	if (XGetWMProtocols(X_Dpy, cc->win, &p, &j)) {
		for (i = 0; i < j; i++) {
			if (p[i] == cwmh[WM_DELETE_WINDOW])
				cc->flags |= CLIENT_WM_DELETE_WINDOW;
			else if (p[i] == cwmh[WM_TAKE_FOCUS])
				cc->flags |= CLIENT_WM_TAKE_FOCUS;
		}
		XFree(p);
	}
	client_recheck_focus(cc);
}

void
client_wm_hints(struct client_ctx *cc)
{
	XWMHints	*wmh;

	cc->flags &= ~(CLIENT_INPUT | CLIENT_NOINPUT);
	if ((wmh = XGetWMHints(X_Dpy, cc->win)) != NULL) {
		if (wmh->flags & InputHint)
			cc->flags |= wmh->input ? CLIENT_INPUT : CLIENT_NOINPUT;
		/* WM_HINTS raises alerts; activation or EWMH dismisses them. */
		if ((wmh->flags & XUrgencyHint) && !(cc->flags & CLIENT_ACTIVE))
			cc->flags |= CLIENT_URGENCY;
		if ((wmh->flags & StateHint))
			cc->initial_state = wmh->initial_state;
		XFree(wmh);
	}
	client_recheck_focus(cc);
}

void
client_close(struct client_ctx *cc)
{
	if (cc->flags & CLIENT_IGNORE)
		return;
	if (cc->flags & CLIENT_WM_DELETE_WINDOW)
		xu_send_clientmsg(cc->win, cwmh[WM_DELETE_WINDOW], CurrentTime);
	else
		XKillClient(X_Dpy, cc->win);
}

void
client_set_name(struct client_ctx *cc)
{
	struct winname	*wn, *wnnxt;
	int		 i = 0;

	free(cc->name);
	if (!xu_get_strprop(cc->win, ewmh[_NET_WM_NAME], &cc->name))
		if (!xu_get_strprop(cc->win, XA_WM_NAME, &cc->name))
			cc->name = xstrdup("");

	TAILQ_FOREACH_SAFE(wn, &cc->nameq, entry, wnnxt) {
		if (strcmp(wn->name, cc->name) == 0) {
			TAILQ_REMOVE(&cc->nameq, wn, entry);
			free(wn->name);
			free(wn);
		}
		i++;
	}
	wn = xmalloc(sizeof(*wn));
	wn->name = xstrdup(cc->name);
	TAILQ_INSERT_TAIL(&cc->nameq, wn, entry);

	/* Garbage collection. */
	if ((i + 1) > Conf.nameqlen) {
		wn = TAILQ_FIRST(&cc->nameq);
		TAILQ_REMOVE(&cc->nameq, wn, entry);
		free(wn->name);
		free(wn);
	}
}

/* Translate client coordinates to the outer border, one axis at a time. */
void
client_apply_gravity(const struct client_ctx *cc, unsigned long mask,
    XWindowChanges *wc, int border_delta)
{
	int		 gravity = cc->hint.gravity;
	int		 gx, gy;
	long long	 x = wc->x, y = wc->y;

	if (cc->flags & CLIENT_IGNORE)
		return;

	if (gravity == StaticGravity) {
		/* The content origin stays fixed on a resize. */
		gx = gy = 1;
		mask &= ~(CWWidth | CWHeight);
	} else {
		/* X11 numbers the nine compass positions in row-major order. */
		gx = (gravity - NorthWestGravity) % 3;
		gy = (gravity - NorthWestGravity) / 3;
	}

	/* Round the old and new reference points separately to avoid drift. */
	if (mask & CWX)
		x -= (long long)gx * border_delta;
	else if (mask & CWWidth)
		x += cc->geom.w * gx / 2 - wc->width * gx / 2;
	if (mask & CWY)
		y -= (long long)gy * border_delta;
	else if (mask & CWHeight)
		y += cc->geom.h * gy / 2 - wc->height * gy / 2;

	/* Core X11 positions are signed 16-bit values. */
	wc->x = MAX(SHRT_MIN, MIN(x, SHRT_MAX));
	wc->y = MAX(SHRT_MIN, MIN(y, SHRT_MAX));
}

static void
client_placement(struct client_ctx *cc, int initial_border)
{
	struct screen_ctx	*sc = cc->sc;

	/* Ignored windows keep their position; only fix edge alignment. */
	if (cc->flags & CLIENT_IGNORE) {
		if (cc->geom.x + cc->geom.w + 2 * initial_border == sc->view.w)
			cc->geom.x += 2 * initial_border;
		if (cc->geom.y + cc->geom.h + 2 * initial_border == sc->view.h)
			cc->geom.y += 2 * initial_border;
		return;
	}

	if (cc->hint.flags & (USPosition | PPosition)) {
		XWindowChanges wc = { .x = cc->geom.x, .y = cc->geom.y };

		/* A withdrawn window may still have the border we gave it. */
		client_apply_gravity(cc, CWX | CWY, &wc,
		    cc->bwidth - initial_border);
		cc->geom.x = wc.x;
		cc->geom.y = wc.y;
		if (cc->geom.x >= sc->view.w)
			cc->geom.x = sc->view.w - cc->bwidth - 1;
		if (cc->geom.x + cc->geom.w + cc->bwidth <= 0)
			cc->geom.x = -(cc->geom.w + cc->bwidth - 1);
		if (cc->geom.y >= sc->view.h)
			cc->geom.y = sc->view.h - cc->bwidth - 1;
		if (cc->geom.y + cc->geom.h + cc->bwidth <= 0)
			cc->geom.y = -(cc->geom.h + cc->bwidth - 1);
	} else {
		struct geom	 area;
		int		 xmouse, ymouse;

		xu_ptr_get(sc->rootwin, &xmouse, &ymouse);
		area = screen_area(sc, xmouse, ymouse, 1);

		/* Reserve both borders before fitting the content. */
		area.w = MAX(1, area.w - 2LL * cc->bwidth);
		area.h = MAX(1, area.h - 2LL * cc->bwidth);
		cc->geom.w = MIN(cc->geom.w, area.w);
		cc->geom.h = MIN(cc->geom.h, area.h);
		cc->geom.x = MAX(area.x, MIN(xmouse - cc->geom.w / 2,
		    area.x + area.w - cc->geom.w));
		cc->geom.y = MAX(area.y, MIN(ymouse - cc->geom.h / 2,
		    area.y + area.h - cc->geom.h));
	}
}

void
client_mtf(struct client_ctx *cc)
{
	struct screen_ctx	*sc = cc->sc;

	TAILQ_REMOVE(&sc->clientq, cc, entry);
	TAILQ_INSERT_HEAD(&sc->clientq, cc, entry);
}

void
client_get_sizehints(struct client_ctx *cc)
{
	long		 tmp;
	XSizeHints	 size;

	if (!XGetWMNormalHints(X_Dpy, cc->win, &size, &tmp))
		size.flags = 0;

	/* A property update replaces all hints, including omitted fields. */
	memset(&cc->hint, 0, sizeof(cc->hint));
	cc->hint.flags = size.flags;
	cc->hint.gravity = NorthWestGravity;
	if ((size.flags & PWinGravity) && size.win_gravity >= NorthWestGravity &&
	    size.win_gravity <= StaticGravity)
		cc->hint.gravity = size.win_gravity;

	if (size.flags & PBaseSize) {
		cc->hint.basew = size.base_width;
		cc->hint.baseh = size.base_height;
	} else if (size.flags & PMinSize) {
		cc->hint.basew = size.min_width;
		cc->hint.baseh = size.min_height;
	}
	if (size.flags & PMinSize) {
		cc->hint.minw = size.min_width;
		cc->hint.minh = size.min_height;
	} else if (size.flags & PBaseSize) {
		cc->hint.minw = size.base_width;
		cc->hint.minh = size.base_height;
	}
	if (size.flags & PMaxSize) {
		cc->hint.maxw = size.max_width;
		cc->hint.maxh = size.max_height;
	}
	if (size.flags & PResizeInc) {
		cc->hint.incw = size.width_inc;
		cc->hint.inch = size.height_inc;
	}
	cc->hint.incw = MAX(1, cc->hint.incw);
	cc->hint.inch = MAX(1, cc->hint.inch);
	cc->hint.minw = MAX(1, cc->hint.minw);
	cc->hint.minh = MAX(1, cc->hint.minh);

	if (size.flags & PAspect) {
		if (size.min_aspect.x > 0)
			cc->hint.mina = (float)size.min_aspect.y /
			    size.min_aspect.x;
		if (size.max_aspect.y > 0)
			cc->hint.maxa = (float)size.max_aspect.x /
			    size.max_aspect.y;
	}
	cc->dim.w = (cc->geom.w - cc->hint.basew) / cc->hint.incw;
	cc->dim.h = (cc->geom.h - cc->hint.baseh) / cc->hint.inch;
}

void
client_apply_sizehints(struct client_ctx *cc)
{
	Bool		 baseismin;

	baseismin = (cc->hint.basew == cc->hint.minw) &&
	    (cc->hint.baseh == cc->hint.minh);

	/* temporarily remove base dimensions, ICCCM 4.1.2.3 */
	if (!baseismin) {
		cc->geom.w -= cc->hint.basew;
		cc->geom.h -= cc->hint.baseh;
	}

	/* adjust for aspect limits */
	if (cc->hint.mina && cc->hint.maxa &&
	    cc->geom.w > 0 && cc->geom.h > 0) {
		if (cc->hint.maxa < (float)cc->geom.w / cc->geom.h)
			cc->geom.w = cc->geom.h * cc->hint.maxa;
		else if (cc->hint.mina < (float)cc->geom.h / cc->geom.w)
			cc->geom.h = cc->geom.w * cc->hint.mina;
	}

	/* remove base dimensions for increment */
	if (baseismin) {
		cc->geom.w -= cc->hint.basew;
		cc->geom.h -= cc->hint.baseh;
	}

	/* adjust for increment value */
	cc->geom.w -= cc->geom.w % cc->hint.incw;
	cc->geom.h -= cc->geom.h % cc->hint.inch;

	/* restore base dimensions */
	cc->geom.w += cc->hint.basew;
	cc->geom.h += cc->hint.baseh;

	/* adjust for min width/height */
	cc->geom.w = MAX(cc->geom.w, cc->hint.minw);
	cc->geom.h = MAX(cc->geom.h, cc->hint.minh);

	/* adjust for max width/height */
	if (cc->hint.maxw)
		cc->geom.w = MIN(cc->geom.w, cc->hint.maxw);
	if (cc->hint.maxh)
		cc->geom.h = MIN(cc->geom.h, cc->hint.maxh);
}

static void
client_mwm_hints(struct client_ctx *cc)
{
	struct mwm_hints	*mwmh;

	if (xu_get_prop(cc->win, cwmh[_MOTIF_WM_HINTS],
	    cwmh[_MOTIF_WM_HINTS], MWM_HINTS_ELEMENTS,
	    (unsigned char **)&mwmh) <= 0)
		return;

	if ((mwmh->flags & MWM_HINTS_DECORATIONS) &&
	    !(mwmh->decorations & MWM_DECOR_ALL)) {
		if (!(mwmh->decorations & MWM_DECOR_BORDER))
			cc->bwidth = 0;
	}
	XFree(mwmh);
}

static void
client_inherit_ignore(struct client_ctx *cc, struct client_ctx *tc)
{
	int resize = cc->flags & (CLIENT_FULLSCREEN | CLIENT_MAXFLAGS);

	/* Fullscreen may have saved an already maximized geometry. */
	if (cc->flags & CLIENT_FULLSCREEN)
		cc->geom = cc->fullgeom;
	if (cc->flags & CLIENT_HMAXIMIZED) {
		cc->geom.x = cc->savegeom.x;
		cc->geom.w = cc->savegeom.w;
	}
	if (cc->flags & CLIENT_VMAXIMIZED) {
		cc->geom.y = cc->savegeom.y;
		cc->geom.h = cc->savegeom.h;
	}
	cc->flags &= ~(CLIENT_FULLSCREEN | CLIENT_MAXFLAGS | CLIENT_STICKY);
	cc->flags |= CLIENT_IGNORE | CLIENT_FREEZE;
	cc->bwidth = cc->obwidth = tc->bwidth;
	if (resize)
		client_apply_geom(cc);
}

static void
client_read_transient(struct client_ctx *cc)
{
	struct client_ctx	*tc;

	if (!XGetTransientForHint(X_Dpy, cc->win, &cc->transient_for)) {
		cc->transient_for = None;
		return;
	}
	if ((tc = client_find(cc->transient_for)) != NULL) {
		if (tc->flags & CLIENT_IGNORE)
			client_inherit_ignore(cc, tc);
		if (tc->flags & CLIENT_ABOVE)
			cc->flags |= CLIENT_ABOVE;
	}
}

static void
client_sync_ignore(struct client_ctx *cc)
{
	if (cc->gc)
		group_assign(NULL, cc);
	if (cc->flags & CLIENT_HIDDEN)
		client_show(cc);
	else
		client_draw_border(cc);
	xu_ewmh_set_net_wm_state(cc);
}

/* A transient may already be managed when its parent first becomes ignored. */
static void
client_ignore_transients(struct client_ctx *tc)
{
	SLIST_HEAD(, client_ctx) pending = SLIST_HEAD_INITIALIZER(pending);
	struct client_ctx	*cc;

	SLIST_INSERT_HEAD(&pending, tc, ignore_entry);
	while ((tc = SLIST_FIRST(&pending)) != NULL) {
		SLIST_REMOVE_HEAD(&pending, ignore_entry);
		TAILQ_FOREACH(cc, &tc->sc->clientq, entry) {
			if (cc->transient_for != tc->win ||
			    (cc->flags & CLIENT_IGNORE))
				continue;
			client_inherit_ignore(cc, tc);
			client_sync_ignore(cc);
			SLIST_INSERT_HEAD(&pending, cc, ignore_entry);
		}
	}
}

void
client_transient(struct client_ctx *cc)
{
	int	 oflags = cc->flags;

	client_read_transient(cc);
	if ((cc->flags & CLIENT_ABOVE) && !(oflags & CLIENT_ABOVE)) {
		if (!(cc->flags & CLIENT_HIDDEN))
			client_raise(cc);
		xu_ewmh_set_net_wm_state(cc);
	}
	if ((cc->flags & CLIENT_IGNORE) && !(oflags & CLIENT_IGNORE)) {
		client_sync_ignore(cc);
		client_ignore_transients(cc);
	} else
		client_draw_border(cc);
}

int
client_inbound(struct client_ctx *cc, int x, int y)
{
	return(x < cc->geom.w && x >= 0 &&
	    y < cc->geom.h && y >= 0);
}

int
client_snapcalc(int n0, int n1, int e0, int e1, int snapdist)
{
	int	 s0, s1;

	s0 = s1 = 0;

	if (abs(e0 - n0) <= snapdist)
		s0 = e0 - n0;

	if (abs(e1 - n1) <= snapdist)
		s1 = e1 - n1;

	/* possible to snap in both directions */
	if (s0 != 0 && s1 != 0)
		if (abs(s0) < abs(s1))
			return s0;
		else
			return s1;
	else if (s0 != 0)
		return s0;
	else if (s1 != 0)
		return s1;
	else
		return 0;
}

static int
client_tileable(struct client_ctx *cc)
{
	/* Fullscreen sets FREEZE implicitly and tiling exits that mode. */
	return !(cc->flags & (CLIENT_HIDDEN | CLIENT_IGNORE)) &&
	    (!(cc->flags & CLIENT_FREEZE) || (cc->flags & CLIENT_FULLSCREEN));
}

/* Use the window center for both master and peers, even inside a gap. */
static struct region_ctx *
client_tile_region(struct client_ctx *cc)
{
	return region_find(cc->sc, cc->geom.x + cc->geom.w / 2,
	    cc->geom.y + cc->geom.h / 2);
}

static int
client_tile_member(struct client_ctx *ci, struct client_ctx *master,
    struct region_ctx *region)
{
	return ci != master && ci->gc == master->gc && client_tileable(ci) &&
	    client_tile_region(ci) == region;
}

static void
client_tile(struct client_ctx *cc, int vertical)
{
	struct tile {
		struct client_ctx	*cc;
		struct geom		 geom;
	}			*tiles;
	struct client_ctx	*ci, *active;
	struct screen_ctx	*sc = cc->sc;
	struct region_ctx	*region;
	struct geom		 area, master, peer;
	int			 i, n = 0, pct, size, step, border;
	int			 follow;

	if (!client_tileable(cc))
		return;

	region = client_tile_region(cc);
	area = region ? region->work : sc->work;
	if (2LL * cc->obwidth >= MIN(area.w, area.h))
		return;

	/* Size the master in content pixels, then split the outer rectangles. */
	border = 2 * cc->obwidth;
	size = (vertical ? area.w : area.h) - border;
	pct = vertical ? Conf.vtile : Conf.htile;
	if (pct > 0)
		size = size * pct / 100;
	else {
		master = (cc->flags & CLIENT_FULLSCREEN) ? cc->fullgeom : cc->geom;
		size = vertical ? master.w : master.h;
	}
	if (size <= 0 || size >= (vertical ? area.w : area.h) - border)
		return;

	TAILQ_FOREACH(ci, &sc->clientq, entry) {
		if (client_tile_member(ci, cc, region))
			n++;
	}
	if (n == 0)
		return;

	master = peer = area;
	if (vertical) {
		master.w = size + border;
		peer.x += master.w;
		peer.w -= master.w;
		step = area.h / n;
	} else {
		master.h = size + border;
		peer.y += master.h;
		peer.h -= master.h;
		step = area.w / n;
	}

	/* Check every slot before resizing or clearing any window's state. */
	tiles = xreallocarray(NULL, n + 1, sizeof(*tiles));
	tiles[0].cc = cc;
	tiles[0].geom = master;
	i = 0;
	TAILQ_FOREACH(ci, &sc->clientq, entry) {
		if (!client_tile_member(ci, cc, region))
			continue;
		tiles[++i].cc = ci;
		if (vertical) {
			peer.h = step + (i == n ? area.h % n : 0);
			tiles[i].geom = peer;
			peer.y += peer.h;
		} else {
			peer.w = step + (i == n ? area.w % n : 0);
			tiles[i].geom = peer;
			peer.x += peer.w;
		}
		if (2LL * ci->obwidth >= MIN(peer.w, peer.h))
			goto out;
	}
	active = client_current(sc);
	follow = active && (active == cc || client_tile_member(active, cc, region))
	    && client_ptr_capture(active);
	for (i = 0; i <= n; i++) {
		ci = tiles[i].cc;
		ci->geom = tiles[i].geom;
		ci->geom.w -= 2 * ci->obwidth;
		ci->geom.h -= 2 * ci->obwidth;
		client_resize(ci, 1);
	}
	if (active)
		client_ptr_restore(active, follow);
out:
	free(tiles);
}

void
client_htile(struct client_ctx *cc)
{
	client_tile(cc, 0);
}

void
client_vtile(struct client_ctx *cc)
{
	client_tile(cc, 1);
}
