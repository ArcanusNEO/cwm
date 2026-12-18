/*
 * calmwm - the calm window manager
 *
 * Copyright (c) 2004 Martin Murray <mmurray@monkey.org>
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

/* For FreeBSD. */
#define _WITH_GETLINE

#include <sys/types.h>
#include "queue.h"
#include <sys/stat.h>

#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <paths.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "calmwm.h"

#define HASH_MARKER	"|1|"

extern volatile sig_atomic_t	 cwm_status;

static void kbfunc_amount(int, int, int *, int *);
static void kbfunc_client_move_kb(void *, struct cargs *);
static void kbfunc_client_move_mb(void *, struct cargs *);
static void kbfunc_client_resize_kb(void *, struct cargs *);
static void kbfunc_client_resize_mb(void *, struct cargs *);
static int kbfunc_resize_dim(long long);

void
kbfunc_cwm_status(void *ctx, struct cargs *cargs)
{
	cwm_status = cargs->flag;
}

static void
kbfunc_amount(int flags, int amt, int *mx, int *my)
{
#define CWM_FACTOR 10

	if (flags & CWM_BIGAMOUNT)
		amt *= CWM_FACTOR;

	switch (flags & (CWM_UP | CWM_DOWN | CWM_LEFT | CWM_RIGHT)) {
	case CWM_UP:
		*my -= amt;
		break;
	case CWM_DOWN:
		*my += amt;
		break;
	case CWM_RIGHT:
		*mx += amt;
		break;
	case CWM_LEFT:
		*mx -= amt;
		break;
	}
}

void
kbfunc_ptrmove(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ctx;
	int			 x, y;
	int			 mx = 0, my = 0;

	kbfunc_amount(cargs->flag, Conf.mamount, &mx, &my);

	xu_ptr_get(sc->rootwin, &x, &y);
	xu_ptr_set(sc->rootwin, x + mx, y + my);
}

void
kbfunc_client_move(void *ctx, struct cargs *cargs)
{
	if (cargs->xev == CWM_XEV_BTN)
		kbfunc_client_move_mb(ctx, cargs);
	else
		kbfunc_client_move_kb(ctx, cargs);
}

void
kbfunc_client_resize(void *ctx, struct cargs *cargs)
{
	if (cargs->xev == CWM_XEV_BTN)
		kbfunc_client_resize_mb(ctx, cargs);
	else
		kbfunc_client_resize_kb(ctx, cargs);
}

static void
kbfunc_client_move_kb(void *ctx, struct cargs *cargs)
{
	struct client_ctx	*cc = ctx;
	struct screen_ctx	*sc = cc->sc;
	int			 mx = 0, my = 0, follow;

	if (cc->flags & CLIENT_FREEZE)
		return;

	kbfunc_amount(cargs->flag, Conf.mamount, &mx, &my);

	follow = client_ptr_capture(cc);
	cc->geom.x += mx;
	if (cc->geom.x < -(cc->geom.w + cc->bwidth - 1))
		cc->geom.x = -(cc->geom.w + cc->bwidth - 1);
	if (cc->geom.x > (sc->view.w - cc->bwidth - 1))
		cc->geom.x = sc->view.w - cc->bwidth - 1;
	cc->geom.y += my;
	if (cc->geom.y < -(cc->geom.h + cc->bwidth - 1))
		cc->geom.y = -(cc->geom.h + cc->bwidth - 1);
	if (cc->geom.y > (sc->view.h - cc->bwidth - 1))
		cc->geom.y = sc->view.h - cc->bwidth - 1;

	/* Keyboard moves are discrete steps; only the mouse drag snaps. */
	client_move(cc);
	client_ptr_restore(cc, follow);
}

/* Rate-limit motion, but always finish a drag at the release coordinates. */
static int
kbfunc_drag_point(Time *last, int *x, int *y)
{
	XEvent	 ev;

	for (;;) {
		XMaskEvent(X_Dpy, MOUSEMASK, &ev);
		switch (ev.type) {
		case MotionNotify:
			if (*last && ev.xmotion.time - *last <= 1000 / 120)
				continue;
			*last = ev.xmotion.time;
			*x = ev.xmotion.x_root;
			*y = ev.xmotion.y_root;
			return MotionNotify;
		case ButtonRelease:
			/* A click without motion must not resize or snap. */
			if (!*last)
				return 0;
			*x = ev.xbutton.x_root;
			*y = ev.xbutton.y_root;
			return ButtonRelease;
		}
	}
}

static void
kbfunc_client_move_mb(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ((struct client_ctx *)ctx)->sc;
	struct client_ctx	*cc = client_current(sc);
	Time			 ltime = 0;
	struct geom		 area;
	int			 type, x, y, dx, dy;

	/* The passive grab may belong to a window covering the selection. */
	if (!cc || (cc->flags & CLIENT_FREEZE) || !client_ptr_capture(cc))
		return;

	xu_ptr_get(cc->win, &dx, &dy);

	if (XGrabPointer(X_Dpy, sc->rootwin, False, MOUSEMASK,
	    GrabModeAsync, GrabModeAsync, None, Conf.cursor[CF_MOVE],
	    CurrentTime) != GrabSuccess)
		return;

	client_raise(cc);
	screen_prop_win_create(sc, cc->win);
	screen_prop_win_draw(sc, "%+5d%+5d", cc->geom.x, cc->geom.y);
	do {
		if (!(type = kbfunc_drag_point(&ltime, &x, &y)))
			break;
		x -= dx + cc->bwidth;
		y -= dy + cc->bwidth;
		area = screen_area(sc, x + cc->geom.w / 2,
		    y + cc->geom.h / 2, 1);
		x += client_snapcalc(x, x + cc->geom.w + 2 * cc->bwidth,
		    area.x, area.x + area.w, sc->snapdist);
		y += client_snapcalc(y, y + cc->geom.h + 2 * cc->bwidth,
		    area.y, area.y + area.h, sc->snapdist);
		if (x == cc->geom.x && y == cc->geom.y)
			continue;
		cc->geom.x = x;
		cc->geom.y = y;
		client_move(cc);
		if (type == MotionNotify)
			screen_prop_win_draw(sc, "%+5d%+5d", x, y);
	} while (type == MotionNotify);
	screen_prop_win_destroy(sc);
	XUngrabPointer(X_Dpy, CurrentTime);
	client_ptr_restore(cc, 1);
}

static int
kbfunc_resize_dim(long long dim)
{
	/* Width and height in core X11 requests are CARD16. */
	return MAX(1, MIN(65535, dim));
}

static void
kbfunc_client_resize_kb(void *ctx, struct cargs *cargs)
{
	struct client_ctx	*cc = ctx;
	int			 mx = 0, my = 0, follow;
	int			 amt = 1;
	int			 inset = 0;
	long long		 w, h;

	if (cc->flags & CLIENT_FREEZE)
		return;

	if (!(cc->hint.flags & PResizeInc))
		amt = Conf.mamount;

	kbfunc_amount(cargs->flag, amt, &mx, &my);

	follow = client_ptr_capture(cc);
	/* Keep the outer size as a full maximize's border returns. */
	if ((cc->flags & CLIENT_MAXFLAGS) == CLIENT_MAXIMIZED)
		inset = 2 * (cc->obwidth - cc->bwidth);
	w = cc->geom.w + (long long)mx * cc->hint.incw - inset;
	h = cc->geom.h + (long long)my * cc->hint.inch - inset;
	/* Keyboard steps already include the increment; do not round again. */
	if (cc->hint.maxw > 0)
		w = MIN(w, cc->hint.maxw);
	if (cc->hint.maxh > 0)
		h = MIN(h, cc->hint.maxh);
	cc->geom.w = kbfunc_resize_dim(MAX(w, cc->hint.minw));
	cc->geom.h = kbfunc_resize_dim(MAX(h, cc->hint.minh));
	if (cc->geom.x + cc->geom.w + cc->bwidth - 1 < 0)
		cc->geom.x = -(cc->geom.w + cc->bwidth - 1);
	if (cc->geom.y + cc->geom.h + cc->bwidth - 1 < 0)
		cc->geom.y = -(cc->geom.h + cc->bwidth - 1);

	client_resize(cc, 1);
	client_ptr_restore(cc, follow);
}

static void
kbfunc_client_resize_mb(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ((struct client_ctx *)ctx)->sc;
	struct client_ctx	*cc = client_current(sc);
	Time			 ltime = 0;
	int			 type, x, y, w, h;
	int			 shrink = 0;

	if (!cc || (cc->flags & CLIENT_FREEZE) || !client_ptr_capture(cc))
		return;

	/* Start on the border that client_resize(cc, 1) restores. */
	if ((cc->flags & CLIENT_MAXFLAGS) == CLIENT_MAXIMIZED)
		shrink = cc->obwidth - cc->bwidth;

	client_raise(cc);

	xu_ptr_set(cc->win, cc->geom.w - shrink, cc->geom.h - shrink);

	if (XGrabPointer(X_Dpy, sc->rootwin, False, MOUSEMASK,
	    GrabModeAsync, GrabModeAsync, None, Conf.cursor[CF_RESIZE],
	    CurrentTime) != GrabSuccess) {
		client_ptr_restore(cc, 1);
		return;
	}

	screen_prop_win_create(sc, cc->win);
	screen_prop_win_draw(sc, "%4d x %-4d", cc->dim.w, cc->dim.h);
	do {
		if (!(type = kbfunc_drag_point(&ltime, &x, &y)))
			break;
		w = cc->geom.w;
		h = cc->geom.h;
		cc->geom.w = kbfunc_resize_dim(x - cc->geom.x - cc->obwidth);
		cc->geom.h = kbfunc_resize_dim(y - cc->geom.y - cc->obwidth);
		client_apply_sizehints(cc);
		cc->geom.w = kbfunc_resize_dim(cc->geom.w);
		cc->geom.h = kbfunc_resize_dim(cc->geom.h);
		if (w == cc->geom.w && h == cc->geom.h)
			continue;
		client_resize(cc, 1);
		if (type == MotionNotify)
			screen_prop_win_draw(sc, "%4d x %-4d", cc->dim.w,
			    cc->dim.h);
	} while (type == MotionNotify);
	screen_prop_win_destroy(sc);
	XUngrabPointer(X_Dpy, CurrentTime);
	client_ptr_restore(cc, 1);
}

void
kbfunc_client_snap(void *ctx, struct cargs *cargs)
{
	struct client_ctx	*cc = ctx;
	struct screen_ctx	*sc = cc->sc;
	struct geom		 area;
	int			 flags, follow;

	if (cc->flags & (CLIENT_IGNORE | CLIENT_FREEZE))
		return;

	area = screen_area(sc,
	    cc->geom.x + cc->geom.w / 2,
	    cc->geom.y + cc->geom.h / 2, 1);

	follow = client_ptr_capture(cc);
	flags = cargs->flag;
	while (flags) {
		if (flags & CWM_UP) {
			cc->geom.y = area.y;
			flags &= ~CWM_UP;
		}
		if (flags & CWM_LEFT) {
			cc->geom.x = area.x;
			flags &= ~CWM_LEFT;
		}
		if (flags & CWM_RIGHT) {
			cc->geom.x = area.x + area.w - cc->geom.w -
			    (cc->bwidth * 2);
			flags &= ~CWM_RIGHT;
		}
		if (flags & CWM_DOWN) {
			cc->geom.y = area.y + area.h - cc->geom.h -
			    (cc->bwidth * 2);
			flags &= ~CWM_DOWN;
		}
		if (flags & CWM_CENTER) {
			cc->geom.x = area.x +
			    (area.w - cc->geom.w - (cc->bwidth * 2)) / 2;
			cc->geom.y = area.y +
			    (area.h - cc->geom.h - (cc->bwidth * 2)) / 2;
			flags &= ~CWM_CENTER;
		}
	}
	client_move(cc);
	client_ptr_restore(cc, follow);
}

void
kbfunc_client_close(void *ctx, struct cargs *cargs)
{
	client_close(ctx);
}

void
kbfunc_client_lower(void *ctx, struct cargs *cargs)
{
	client_ptr_save(ctx);
	client_lower(ctx);
}

void
kbfunc_client_raise(void *ctx, struct cargs *cargs)
{
	client_raise(ctx);
}

void
kbfunc_client_hide(void *ctx, struct cargs *cargs)
{
	client_hide(ctx);
}

void
kbfunc_client_toggle_freeze(void *ctx, struct cargs *cargs)
{
	client_toggle_freeze(ctx);
}

void
kbfunc_client_toggle_sticky(void *ctx, struct cargs *cargs)
{
	client_toggle_sticky(ctx);
}

void
kbfunc_client_toggle_above(void *ctx, struct cargs *cargs)
{
	struct client_ctx	*cc = ctx;

	if (cc->flags & CLIENT_IGNORE)
		return;

	client_toggle_above(cc);
}

void
kbfunc_client_toggle_fullscreen(void *ctx, struct cargs *cargs)
{
	client_toggle_fullscreen(ctx);
}

void
kbfunc_client_toggle_maximize(void *ctx, struct cargs *cargs)
{
	client_toggle_maximize(ctx);
}

void
kbfunc_client_toggle_hmaximize(void *ctx, struct cargs *cargs)
{
	client_toggle_hmaximize(ctx);
}

void
kbfunc_client_toggle_vmaximize(void *ctx, struct cargs *cargs)
{
	client_toggle_vmaximize(ctx);
}

void
kbfunc_client_htile(void *ctx, struct cargs *cargs)
{
	client_htile(ctx);
}

void
kbfunc_client_vtile(void *ctx, struct cargs *cargs)
{
	client_vtile(ctx);
}

static int
client_can_cycle(struct client_ctx *cc)
{
	return client_can_focus(cc) && !(cc->flags &
	    (CLIENT_IGNORE | CLIENT_SKIP_TASKBAR | CLIENT_SKIP_PAGER));
}

static int
kbfunc_grab_keyboard(Window win, unsigned int mods)
{
	XkbStateRec	state;

	mods &= ~ShiftMask;
	if (!mods || XGrabKeyboard(X_Dpy, win, True, GrabModeAsync,
	    GrabModeAsync, CurrentTime) != GrabSuccess)
		return 0;

	/* A release before the grab may have gone to the old focus. */
	if (XkbGetState(X_Dpy, XkbUseCoreKbd, &state) == Success &&
	    (state.base_mods & mods) == mods)
		return 1;

	XUngrabKeyboard(X_Dpy, CurrentTime);
	return 0;
}

void
kbfunc_client_cycle(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ctx;
	struct client_ctx	*newcc, *oldcc, *prevcc;
	int			 again = 1, flags = cargs->flag;

	if (TAILQ_EMPTY(&sc->clientq))
		return;

	prevcc = TAILQ_FIRST(&sc->clientq);
	oldcc = client_current(sc);
	if (oldcc == NULL)
		oldcc = (flags & CWM_CYCLE_REVERSE) ?
		    TAILQ_LAST(&sc->clientq, client_q) :
		    TAILQ_FIRST(&sc->clientq);
	if ((flags & CWM_CYCLE_INCLASS) && oldcc->res_class == NULL)
		return;

	newcc = oldcc;
	while (again) {
		again = 0;

		newcc = (flags & CWM_CYCLE_REVERSE) ? client_prev(newcc) :
		    client_next(newcc);

		if (!client_can_cycle(newcc) ||
		    ((flags & CWM_CYCLE_INGROUP) &&
		    (newcc->gc != oldcc->gc)) ||
		    ((flags & CWM_CYCLE_INCLASS) &&
		    (newcc->res_class == NULL ||
		    strcmp(newcc->res_class, oldcc->res_class) != 0)))
			again = 1;

		/* Stop after a full pass. */
		if (newcc == oldcc) {
			if (again)
				return;
			break;
		}
	}

	if (cargs->xev == CWM_XEV_KEY)
		sc->cycling = kbfunc_grab_keyboard(sc->rootwin, cargs->modmask);
	else
		sc->cycling = (cargs->modmask & ~ShiftMask) != 0;

	client_ptr_save(oldcc);
	if (client_can_focus(prevcc))
		client_raise(prevcc);
	client_raise(newcc);

	/* When no client is active, return to the last active one. */
	if (!(oldcc->flags & CLIENT_ACTIVE) && client_can_cycle(oldcc)) {
		client_raise(oldcc);
		newcc = oldcc;
	}
	client_focus(newcc);
}

void
kbfunc_client_toggle_group(void *ctx, struct cargs *cargs)
{
	struct client_ctx	*cc = ctx;
	int			 highlight;

	highlight = cargs->xev == CWM_XEV_BTN ||
	    kbfunc_grab_keyboard(cc->win, cargs->modmask);

	group_toggle_membership(cc, highlight);
}

void
kbfunc_client_movetogroup(void *ctx, struct cargs *cargs)
{
	group_movetogroup(ctx, cargs->flag);
}

void
kbfunc_group_only(void *ctx, struct cargs *cargs)
{
	group_only(ctx, cargs->flag);
}

void
kbfunc_group_last(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ctx;

	group_only(ctx, sc->group_last->num);
}

void
kbfunc_group_toggle(void *ctx, struct cargs *cargs)
{
	group_toggle(ctx, cargs->flag);
}

void
kbfunc_group_toggle_all(void *ctx, struct cargs *cargs)
{
	group_toggle_all(ctx);
}

void
kbfunc_group_close(void *ctx, struct cargs *cargs)
{
	group_close(ctx, cargs->flag);
}

void
kbfunc_group_cycle(void *ctx, struct cargs *cargs)
{
	group_cycle(ctx, cargs->flag);
}

void
kbfunc_menu_client(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ctx;
	struct client_ctx	*cc, *old_cc;
	struct menu		*mi;
	struct menu_q		 menuq;
	int			 mflags = 0;

	if (cargs->xev == CWM_XEV_BTN)
		mflags |= CWM_MENU_LIST;

	TAILQ_INIT(&menuq);
	TAILQ_FOREACH(cc, &sc->clientq, entry) {
		if ((cargs->flag & CWM_MENU_WINDOW_ALL) ||
		    (cc->flags & CLIENT_HIDDEN))
			menuq_add(&menuq, cc, NULL);
	}

	if ((mi = menu_filter(sc, &menuq, "window", NULL, mflags,
	    search_match_client, search_print_client)) != NULL) {
		cc = (struct client_ctx *)mi->ctx;
		client_show(cc);
		if ((old_cc = client_current(sc)) != NULL)
			client_ptr_save(old_cc);
		client_focus(cc);
	}

	menuq_clear(&menuq);
}

void
kbfunc_menu_cmd(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ctx;
	struct cmd_ctx		*cmd;
	struct menu		*mi;
	struct menu_q		 menuq;
	int			 mflags = 0;

	if (cargs->xev == CWM_XEV_BTN)
		mflags |= CWM_MENU_LIST;

	TAILQ_INIT(&menuq);
	TAILQ_FOREACH(cmd, &Conf.cmdq, entry) {
		if ((strcmp(cmd->name, "lock") == 0) ||
		    (strcmp(cmd->name, "term") == 0))
			continue;
		menuq_add(&menuq, cmd, NULL);
	}

	if ((mi = menu_filter(sc, &menuq, "application", NULL, mflags,
	    search_match_cmd, search_print_cmd)) != NULL) {
		cmd = (struct cmd_ctx *)mi->ctx;
		u_spawn(cmd->path);
	}

	menuq_clear(&menuq);
}

void
kbfunc_menu_group(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ctx;
	struct group_ctx	*gc;
	struct menu		*mi;
	struct menu_q		 menuq;
	int			 mflags = 0;

	if (cargs->xev == CWM_XEV_BTN)
		mflags |= CWM_MENU_LIST;

	TAILQ_INIT(&menuq);
	TAILQ_FOREACH(gc, &sc->groupq, entry) {
		if (group_holds_only_sticky(gc))
			continue;
		menuq_add(&menuq, gc, NULL);
	}

	if ((mi = menu_filter(sc, &menuq, "group", NULL, mflags,
	    search_match_group, search_print_group)) != NULL) {
		gc = (struct group_ctx *)mi->ctx;
		(group_holds_only_hidden(gc)) ?
		    group_show(gc) : group_hide(gc);
	}

	menuq_clear(&menuq);
}

void
kbfunc_menu_wm(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ctx;
	struct cmd_ctx		*wm;
	struct menu		*mi;
	struct menu_q		 menuq;
	int			 mflags = 0;

	if (cargs->xev == CWM_XEV_BTN)
		mflags |= CWM_MENU_LIST;

	TAILQ_INIT(&menuq);
	TAILQ_FOREACH(wm, &Conf.wmq, entry)
		menuq_add(&menuq, wm, NULL);

	if ((mi = menu_filter(sc, &menuq, "wm", NULL, mflags,
	    search_match_wm, search_print_wm)) != NULL) {
		wm = (struct cmd_ctx *)mi->ctx;
		free(Conf.wm_argv);
		Conf.wm_argv = xstrdup(wm->path);
		cwm_status = CWM_EXEC_WM;
	}

	menuq_clear(&menuq);
}

void
kbfunc_menu_exec(void *ctx, struct cargs *cargs)
{
#define NPATHS 256
	struct screen_ctx	*sc = ctx;
	char			**ap, *paths[NPATHS], *path, *pathcpy;
	char			 tpath[PATH_MAX];
	struct stat		 sb;
	DIR			*dirp;
	struct dirent		*dp;
	struct menu		*mi;
	struct menu_q		 menuq;
	int			 l, i;
	int			 mflags = (CWM_MENU_DUMMY | CWM_MENU_FILE);

	TAILQ_INIT(&menuq);

	if ((path = getenv("PATH")) == NULL)
		path = _PATH_DEFPATH;
	pathcpy = path = xstrdup(path);

	for (ap = paths; ap < &paths[NPATHS - 1] &&
	    (*ap = strsep(&pathcpy, ":")) != NULL;) {
		if (**ap != '\0')
			ap++;
	}
	*ap = NULL;
	for (i = 0; i < NPATHS && paths[i] != NULL; i++) {
		if ((dirp = opendir(paths[i])) == NULL)
			continue;

		while ((dp = readdir(dirp)) != NULL) {
			(void)memset(tpath, '\0', sizeof(tpath));
			l = snprintf(tpath, sizeof(tpath), "%s/%s", paths[i],
			    dp->d_name);
			if (l == -1 || l >= sizeof(tpath))
				continue;
			/* Skip everything but regular files and symlinks. */
			if (dp->d_type != DT_REG && dp->d_type != DT_LNK) {
				/* lstat(2) in case d_type isn't supported. */
				if (lstat(tpath, &sb) == -1)
					continue;
				if (!S_ISREG(sb.st_mode) &&
				    !S_ISLNK(sb.st_mode))
					continue;
			}
			if (access(tpath, X_OK) == 0)
				menuq_add(&menuq, NULL, "%s", dp->d_name);
		}
		(void)closedir(dirp);
	}
	free(path);

	if ((mi = menu_filter(sc, &menuq, "exec", NULL, mflags,
	    search_match_exec, search_print_text)) != NULL) {
		if (mi->text[0] == '\0')
			goto out;
		u_spawn(mi->text);
	}
out:
	if (mi != NULL && mi->dummy)
		free(mi);
	menuq_clear(&menuq);
}

void
kbfunc_menu_ssh(void *ctx, struct cargs *cargs)
{
	struct screen_ctx	*sc = ctx;
	struct cmd_ctx		*cmd;
	struct menu		*mi;
	struct menu_q		 menuq;
	FILE			*fp;
	char			*buf, *lbuf, *p;
	char			 hostbuf[_POSIX_HOST_NAME_MAX+1];
	char			 path[PATH_MAX];
	int			 l;
	size_t			 len;
	ssize_t			 slen;
	int			 mflags = (CWM_MENU_DUMMY);

	TAILQ_FOREACH(cmd, &Conf.cmdq, entry) {
		if (strcmp(cmd->name, "term") == 0)
			break;
	}
	TAILQ_INIT(&menuq);

	if ((fp = fopen(Conf.known_hosts, "r")) == NULL) {
		warn("%s: %s", __func__, Conf.known_hosts);
		goto menu;
	}

	lbuf = NULL;
	len = 0;
	while ((slen = getline(&lbuf, &len, fp)) != -1) {
		buf = lbuf;
		if (buf[slen - 1] == '\n')
			buf[slen - 1] = '\0';
		
		/* skip hashed hosts */
		if (strncmp(buf, HASH_MARKER, strlen(HASH_MARKER)) == 0)
			continue;
		for (p = buf; *p != ',' && *p != ' ' && p != buf + slen; p++)
			;
		/* ignore badness */
		if (p - buf + 1 > sizeof(hostbuf))
			continue;
		(void)strlcpy(hostbuf, buf, p - buf + 1);
		menuq_add(&menuq, NULL, "%s", hostbuf);
	}
	free(lbuf);
	if (ferror(fp))
		warn("%s", Conf.known_hosts);
	(void)fclose(fp);
menu:
	if ((mi = menu_filter(sc, &menuq, "ssh", NULL, mflags,
	    search_match_text, search_print_text)) != NULL) {
		if (mi->text[0] == '\0')
			goto out;
		l = snprintf(path, sizeof(path), "%s -T '[ssh] %s' -e ssh %s",
		    cmd->path, mi->text, mi->text);
		if (l == -1 || l >= sizeof(path))
			goto out;
		u_spawn(path);
	}
out:
	if (mi != NULL && mi->dummy)
		free(mi);
	menuq_clear(&menuq);
}

void
kbfunc_client_menu_label(void *ctx, struct cargs *cargs)
{
	struct client_ctx	*cc = ctx;
	struct menu		*mi;
	struct menu_q		 menuq;
	int			 mflags = (CWM_MENU_DUMMY);

	TAILQ_INIT(&menuq);

	mi = menu_filter(cc->sc, &menuq, "label", cc->label, mflags,
	    search_match_text, search_print_text);
	if (mi == NULL)
		return;

	if (!mi->abort) {
		free(cc->label);
		cc->label = xstrdup(mi->text);
	}
	free(mi);
}

void
kbfunc_exec_cmd(void *ctx, struct cargs *cargs)
{
	u_spawn(cargs->cmd);
}

void
kbfunc_exec_term(void *ctx, struct cargs *cargs)
{
	struct cmd_ctx	*cmd;

	TAILQ_FOREACH(cmd, &Conf.cmdq, entry) {
		if (strcmp(cmd->name, "term") == 0)
			u_spawn(cmd->path);
	}
}

void
kbfunc_exec_lock(void *ctx, struct cargs *cargs)
{
	struct cmd_ctx	*cmd;

	TAILQ_FOREACH(cmd, &Conf.cmdq, entry) {
		if (strcmp(cmd->name, "lock") == 0)
			u_spawn(cmd->path);
	}
}
