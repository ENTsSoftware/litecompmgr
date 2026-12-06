
#include <stdio.h>

#include <X11/Xatom.h>

#include "cm-event.h"
#include "cm-root.h"
#include "cm-window.h"
#include "cm-global.h"
#include "cm-util.h"


win *list;

typedef struct _AtomArr {
  Atom *atoms;
  unsigned long n_items;
} AtomArr;


_Static_assert (sizeof(Atom) == sizeof(long),
                "_query_atom_values depends on long-sized atom. See XGetWindowProperty");

/* Upper bound for atom-list properties.  A local client can make
   _NET_WM_STATE arbitrarily large; reading (and allocating) the whole list
   on every PropertyNotify is not acceptable.  The states this compositor
   cares about are always among the first few entries. */
#define MAX_QUERY_ATOMS 256

static AtomArr _query_atom_values(Window window, Atom property) {
  Atom actual_type;
  int actual_format;
  unsigned long n_items, bytes_after;
  Atom *atoms = NULL;
  AtomArr ret;

  set_ignore(g_dpy, NextRequest(g_dpy));
  int result = XGetWindowProperty(g_dpy, window, property, 0, MAX_QUERY_ATOMS,
                                  False, XA_ATOM, &actual_type, &actual_format,
                                  &n_items, &bytes_after, (unsigned char**)&atoms);
  if(result != Success || atoms == NULL){
    if (atoms) XFree(atoms);
    memset(&ret, 0, sizeof(AtomArr));
    return ret;
  }
  if(unlikely(actual_format != 32)){
    fprintf(stderr, "litecompmgr error: expected actual_format==32, got %d\n",
            actual_format);
    XFree(atoms);
    memset(&ret, 0, sizeof(AtomArr));
    return ret;
  }
  ret.atoms = atoms;
  ret.n_items = n_items;
  return ret;
}


static bool win_has_atom(Window window, Atom atom){
  Atom type = None;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int res;

  set_ignore(g_dpy, NextRequest(g_dpy));
  res = XGetWindowProperty(
    g_dpy, window, atom, 0, 0, False,
    AnyPropertyType, &type, &format, &nitems,
    &after, &data);
  if (likely(res == Success && data != NULL )) {
      XFree(data);
      if (likely(type)) return true;
  }
  return false;
}


#define WIN_HASH_SIZE 1024

static win *win_hash[WIN_HASH_SIZE];

static unsigned int
win_hash_index(Window id) {
  id ^= id >> 17;
  id *= 0xed5ad4bbUL;
  id ^= id >> 11;
  return (unsigned int)(id % WIN_HASH_SIZE);
}

void
win_hash_insert(win *w) {
  unsigned int idx = win_hash_index(w->id);
  win **p = &win_hash[idx];

  /* XIDs are reused; drop a stale entry for the same id first. */
  while (*p) {
    if ((*p)->id == w->id) {
      *p = (*p)->hash_next;
      break;
    }
    p = &(*p)->hash_next;
  }
  w->hash_next = win_hash[idx];
  win_hash[idx] = w;
}

void
win_hash_remove(win *w) {
  unsigned int idx = win_hash_index(w->id);
  win **p = &win_hash[idx];

  while (*p) {
    if (*p == w) {
      *p = w->hash_next;
      w->hash_next = NULL;
      return;
    }
    p = &(*p)->hash_next;
  }
}

win* find_win(Window id) {
  win *w;
  for (w = win_hash[win_hash_index(id)]; w; w = w->hash_next) {
    if (w->id == id && !w->destroyed)
      return w;
  }
  return NULL;
}


win* find_win_any_parent(Window w) {
  Window root, parent;
  Window *children;
  win* res = NULL;
  unsigned int nchildren;
  // FIXME: find_win should rather return the window in constant time
  if((res=find_win(w)) != NULL){
      return res;
  }
  set_ignore(g_dpy, NextRequest(g_dpy));
  if (!XQueryTree(g_dpy, w, &root,
      &parent, &children, &nchildren)) {
    return NULL;
  }
  if (children) XFree((char *)children);
  if(parent == root){
      return NULL;
  }
  return find_win_any_parent(parent);
}


bool win_state_is_hidden(Window window) {
  AtomArr atom_arr;
  bool hidden;
  atom_arr = _query_atom_values(window, atom_net_wm_state);
  if(atom_arr.atoms == NULL) {
    return false;
  }
  hidden = false;
  for(unsigned long i=0; i<atom_arr.n_items; i++) {
    // After i3 restart in tabbed mode, a window may be _NET_WM_STATE_HIDDEN AND
    // _NET_WM_STATE_FOCUSED (a bug?), rendering it blank. Let's dissalow hidden
    // focused windows.
    if (atom_arr.atoms[i] == atom_net_wm_state_hidden) {
      hidden = true;
    } else if (atom_arr.atoms[i] == atom_net_wm_state_focused) {
      hidden = false;
      break;
    }
  }
  XFree(atom_arr.atoms);
  return hidden;
}


bool win_is_client(Window window){
  return win_has_atom(window, atom_wm_state);
}


void win_register_client_events(Window window)
{
  XSelectInput(g_dpy, window, PropertyChangeMask);
}
