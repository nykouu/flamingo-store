/* bz-distrobox.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* The containers Flamingo Store keeps with Distrobox, one a system: Arch
 * Linux's (the AUR's packages, on another system), Debian's (.deb files)
 * and Fedora's (.rpm files), each made the first time it is needed */
typedef enum
{
  BZ_BOX_NONE = 0,
  BZ_BOX_ARCH,
  BZ_BOX_DEBIAN,
  BZ_BOX_FEDORA,
} BzBox;

/* Distrobox and something to run its containers with (Podman, Docker) */
gboolean    bz_distrobox_available (void);
/* "flamingo-arch"… */
const char *bz_distrobox_name (BzBox box);
/* "Arch Linux"… */
const char *bz_distrobox_label (BzBox box);
BzBox       bz_distrobox_from_name (const char *name);
/* The container a package file's kind goes in: .pkg.tar.* Arch's, .deb
 * Debian's, .rpm Fedora's */
BzBox       bz_distrobox_for_file (const char *name);

/* Settings › AUR Support in a Container: on, on a system that is not Arch
 * Linux, with Distrobox there */
gboolean    bz_distrobox_aur_wanted (void);

/* @status is told what is being done (made the first time: minutes) */
typedef void (*BzDistroboxStatus) (const char *status,
                                   gpointer    user_data);

/* The container made and ready (its system's tools to build and install
 * in it); blocks: threads and fibers only */
gboolean bz_distrobox_ensure (BzBox              box,
                              BzDistroboxStatus  status,
                              gpointer           user_data,
                              GCancellable      *cancellable,
                              GError           **error);
gboolean bz_distrobox_is_ready (BzBox box);

/* @argv as run in the container: "pkexec" first becomes the container's
 * sudo (it asks no password: the container is the user's); NULL-ended,
 * its strings its own */
GPtrArray *bz_distrobox_argv (BzBox              box,
                              const char *const *argv);

/* Runs @argv in the container, its output in @out; blocks */
gboolean bz_distrobox_run (BzBox              box,
                           const char *const *argv,
                           char             **out,
                           GCancellable      *cancellable,
                           GError           **error);

/* The package's name in a package file (in the container: its tools) */
char *bz_distrobox_package_name (BzBox        box,
                                 const char  *file,
                                 GError     **error);

/* The apps an installed package has (its .desktop files), put in the
 * host's menu with distrobox-export; the menu entries made */
GPtrArray *bz_distrobox_export_apps (BzBox        box,
                                     const char  *package,
                                     GError     **error);
/* and taken out of it again (before the package is removed) */
void       bz_distrobox_unexport_apps (BzBox       box,
                                       const char *package);

/* The packages installed in the container that its repositories do not
 * have (Arch's: the AUR's), name -> version; empty when it is not there */
GHashTable *bz_distrobox_foreign_packages (BzBox         box,
                                           GCancellable *cancellable);

G_END_DECLS
