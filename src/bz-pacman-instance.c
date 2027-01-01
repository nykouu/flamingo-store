/* bz-pacman-instance.c
 *
 * Copyright 2026 nykouu
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/*
 * The system's packages as a backend, beside Flatpak's (BzMultiBackend):
 * pacman's on Arch, and, on the other systems Flamingo supports, APT's
 * (Debian, Ubuntu), DNF's (Fedora) and Zypper's (openSUSE): their
 * repositories' apps, matched to the distribution's AppStream catalogue the
 * same way, installed, updated and removed through pkexec. The AUR is
 * Arch's alone. Names and the rest below speak of pacman's, the first.
 *
 * pacman's:
 *
 * - The apps of pacman's repositories: each app of the distribution's
 *   AppStream catalogue (archlinux-appstream-data) whose package a
 *   repository has (pacman -Sl, so a distribution's own repositories count:
 *   CachyOS's builds of extra's packages are found as theirs).
 * - The AUR: its list of every package (packages-meta-v1.json.gz, fetched
 *   once a day), each package matched to an app of the catalogues (the
 *   distribution's and the Flatpak remotes', as AsPool loads them) by its
 *   name, the last part of the app's ID or the app's name, with the suffixes
 *   of a build (-bin, -git…) dropped; and the system's packages from the AUR
 *   (pacman -Qm), matched or not, for the Library.
 *
 * Every entry takes its app's AppStream ID, so the entry group of an app
 * holds its Flatpaks, its package and its AUR builds, and the install
 * dialog lists each as a source.
 *
 * Installing, updating and removing run pacman through pkexec. Updating a
 * repository's package upgrades the system (pacman -Syu): Arch does not
 * support partial upgrades. A package from the AUR is built only from
 * the build files the user reviewed (bz-aur-review.c): its repositories'
 * dependencies through pkexec, makepkg as the user, then pacman -U.
 */

#define G_LOG_DOMAIN  "FLAMINGO-STORE::PACMAN"
#define BAZAAR_MODULE "entry"

#include "config.h"

#include <appstream.h>
#include <errno.h>
#include <flatpak.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#include "bz-appimage-update.h"
#include "bz-distrobox.h"
#include "bz-appstream-parser.h"
#include "bz-async-texture.h"
#include "bz-aur-review.h"
#include "bz-backend-notification.h"
#include "bz-backend-transaction-op-payload.h"
#include "bz-backend-transaction-op-progress-payload.h"
#include "bz-pacman-entry.h"
#include "bz-pacman-instance.h"
#include "bz-repository.h"
#include "bz-snap.h"
#include "env.h"
#include "io.h"
#include "util.h"

/* (the list with each package's dependencies: which have a window) */
#define AUR_META         "https://aur.archlinux.org/packages-meta-ext-v1.json.gz"
#define AUR_META_MAX_AGE (24 * 60 * 60)

struct _BzPacmanInstance
{
  GObject parent_instance;

  DexScheduler *scheduler;

  GMutex     notif_mutex;
  GPtrArray *notif_channels;

  /* the AUR's packages of no app the catalogues know, made into entries
   * when a search finds them (bz_pacman_instance_search_aur()) */
  GMutex      search_mutex;
  GHashTable *searched; /* (locked search_mutex) package names, and snaps' as "snap::NAME" */
  GHashTable *snap_queries; /* (locked search_mutex) the searches the Snap Store was asked */

  /* ~/Applications, watched: an AppImage put there (Flamingo Files'
   * install) or taken away shows in the Library at once */
  GFileMonitor *appimage_monitor;
  /* the applications folders, watched, and the apps installed by hand
   * the store knows of (the scan's, one at a time) */
  GPtrArray    *desktop_monitors;
  GHashTable   *desktop_known;
  guint         desktop_scan;
  gint          desktop_scanning;
  GHashTable   *appimages; /* the file names there now */
  guint         appimage_scan;

  /* their updates (bz-appimage-update.c), by file name: found by the last
   * look for updates, taken by the update; each AppImage looked for at
   * most once an hour (GitHub answers 60 an hour to a computer) */
  GMutex      appimage_mutex;
  GHashTable *appimage_updates; /* (locked appimage_mutex) BzAppImageUpdate */
  GHashTable *appimage_checked; /* (locked appimage_mutex) when, µs */
  /* the apps from GitHub repositories: their newer releases, by owner/repo */
  GHashTable *github_updates; /* (locked appimage_mutex) BzGithubRelease */
  GHashTable *github_checked; /* (locked appimage_mutex) when, µs */
};

#define APPIMAGE_CHECK_EVERY (G_GINT64_CONSTANT (60 * 60) * G_USEC_PER_SEC)

static void backend_iface_init (BzBackendInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (
    BzPacmanInstance,
    bz_pacman_instance,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE (BZ_TYPE_BACKEND, backend_iface_init))

BZ_DEFINE_DATA (
    task,
    Task,
    {
      BzPacmanInstance *self;
      GCancellable     *cancellable;
    },
    BZ_RELEASE_DATA (self, g_object_unref);
    BZ_RELEASE_DATA (cancellable, g_object_unref))

BZ_DEFINE_DATA (
    transaction,
    Transaction,
    {
      BzPacmanInstance *self;
      GCancellable     *cancellable;
      GPtrArray        *installs;
      GPtrArray        *updates;
      GPtrArray        *removals;
      DexChannel       *channel;
    },
    BZ_RELEASE_DATA (self, g_object_unref);
    BZ_RELEASE_DATA (cancellable, g_object_unref);
    BZ_RELEASE_DATA (installs, g_ptr_array_unref);
    BZ_RELEASE_DATA (updates, g_ptr_array_unref);
    BZ_RELEASE_DATA (removals, g_ptr_array_unref);
    BZ_RELEASE_DATA (channel, dex_unref))

/* ------------------------------------------------------------------ */
/* the system's package manager */

typedef enum
{
  PM_NONE,
  PM_PACMAN,
  PM_APT,
  PM_DNF,
  PM_ZYPPER,
} PackageManager;

/* Which one this system has (pacman first: an Arch system can have dpkg's
 * tools for building), with pkexec to run it as root */
static PackageManager
package_manager (void)
{
  static gsize once = 0;
  static PackageManager pm = PM_NONE;

  if (g_once_init_enter (&once))
    {
      g_autofree char *pkexec = g_find_program_in_path ("pkexec");
      const struct { const char *prog; PackageManager pm; } found[] = {
        { "pacman", PM_PACMAN },
        { "apt-get", PM_APT },
        { "dnf", PM_DNF },
        { "zypper", PM_ZYPPER },
      };

      for (guint i = 0; pkexec != NULL && i < G_N_ELEMENTS (found); i++)
        {
          g_autofree char *path = g_find_program_in_path (found[i].prog);

          /* (APT's needs dpkg's; DNF's and Zypper's rpm's) */
          if (path != NULL &&
              (found[i].pm != PM_APT || g_file_test ("/var/lib/dpkg/status", G_FILE_TEST_EXISTS)))
            {
              pm = found[i].pm;
              break;
            }
        }
      g_once_init_leave (&once, 1);
    }
  return pm;
}

/* ------------------------------------------------------------------ */
/* commands */

/* Runs @argv; its output in @out_output. Blocks: fibers only. */
static gboolean
run_command (const char *const *argv,
             char              **out_output,
             GCancellable       *cancellable,
             GError            **error)
{
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GSubprocess) subprocess       = NULL;
  g_autofree char *output                  = NULL;

  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                        G_SUBPROCESS_FLAGS_STDERR_MERGE);
  /* (its messages in English: the error dialog quotes them) */
  g_subprocess_launcher_setenv (launcher, "LC_ALL", "C.UTF-8", TRUE);
  subprocess = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (subprocess == NULL)
    return FALSE;
  if (!g_subprocess_communicate_utf8 (subprocess, NULL, cancellable, &output, NULL, error))
    return FALSE;
  if (!g_subprocess_get_successful (subprocess))
    {
      gsize len = output != NULL ? strlen (output) : 0;

      /* the end of the output says what went wrong */
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s failed: %s", argv[0],
                   g_strstrip (output != NULL ? output + (len > 1200 ? len - 1200 : 0) : (char *) ""));
      return FALSE;
    }
  if (out_output != NULL)
    *out_output = g_steal_pointer (&output);
  return TRUE;
}

/* Runs @argv as run_command does, handing each line of its output to
 * @on_line as it comes (how far pacman or makepkg has got); @log, when
 * given, gets the output too. Blocks: fibers only. */
static gboolean
run_command_lines (const char *const *argv,
                   const char        *cwd,
                   const char *const *env,
                   const char        *log,
                   void (*on_line) (const char *line, gpointer user_data),
                   gpointer           user_data,
                   GCancellable      *cancellable,
                   GError           **error)
{
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GSubprocess) subprocess       = NULL;
  g_autoptr (GDataInputStream) lines       = NULL;
  g_autoptr (GString) tail                 = g_string_new (NULL);
  g_autoptr (GFileOutputStream) log_out    = NULL;

  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                        G_SUBPROCESS_FLAGS_STDERR_MERGE);
  g_subprocess_launcher_setenv (launcher, "LC_ALL", "C.UTF-8", TRUE);
  for (guint i = 0; env != NULL && env[i] != NULL && env[i + 1] != NULL; i += 2)
    g_subprocess_launcher_setenv (launcher, env[i], env[i + 1], TRUE);
  if (cwd != NULL)
    g_subprocess_launcher_set_cwd (launcher, cwd);
  subprocess = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (subprocess == NULL)
    return FALSE;
  if (log != NULL)
    {
      g_autoptr (GFile) f = g_file_new_for_path (log);
      log_out             = g_file_replace (f, NULL, FALSE, G_FILE_CREATE_NONE, NULL, NULL);
    }

  lines = g_data_input_stream_new (g_subprocess_get_stdout_pipe (subprocess));
  for (;;)
    {
      g_autoptr (GError) read_error = NULL;
      gsize            len          = 0;
      g_autofree char *line         = g_data_input_stream_read_line_utf8 (lines, &len, cancellable, &read_error);

      if (line == NULL)
        {
          if (read_error != NULL && g_error_matches (read_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            {
              g_subprocess_force_exit (subprocess);
              g_propagate_error (error, g_steal_pointer (&read_error));
              return FALSE;
            }
          break;
        }
      if (log_out != NULL)
        {
          g_output_stream_write_all (G_OUTPUT_STREAM (log_out), line, len, NULL, NULL, NULL);
          g_output_stream_write_all (G_OUTPUT_STREAM (log_out), "\n", 1, NULL, NULL, NULL);
        }
      g_string_append (tail, line);
      g_string_append_c (tail, '\n');
      if (tail->len > 4000)
        g_string_erase (tail, 0, tail->len - 2000);
      if (on_line != NULL)
        on_line (line, user_data);
    }
  if (log_out != NULL)
    g_output_stream_close (G_OUTPUT_STREAM (log_out), NULL, NULL);
  if (!g_subprocess_wait (subprocess, cancellable, error))
    {
      g_subprocess_force_exit (subprocess);
      return FALSE;
    }
  if (!g_subprocess_get_successful (subprocess))
    {
      /* the end of the output says what went wrong */
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s failed: %s", argv[0],
                   g_strstrip (tail->str + (tail->len > 1200 ? tail->len - 1200 : 0)));
      return FALSE;
    }
  return TRUE;
}

typedef struct
{
  char    *repo;
  char    *version;
  char    *installed_version; /* (nullable) */
  gboolean upgradable;        /* a newer version than the installed one */
} SyncPackage;

static void
sync_package_free (SyncPackage *pkg)
{
  g_free (pkg->repo);
  g_free (pkg->version);
  g_free (pkg->installed_version);
  g_free (pkg);
}

static gboolean shown_launcher (const char *name,
                                const char *version,
                                char      **out_id,
                                char      **out_title,
                                char      **out_comment);
static void     name_by_launcher (BzEntry    *entry,
                                  const char *id,
                                  const char *title);
static GHashTable *read_local_packages (gboolean      foreign_only,
                                        GCancellable *cancellable,
                                        GError      **error);

/* this machine's architecture as dpkg or rpm name it (an amd64 system's
 * i386 packages, an x86_64 one's i686, are others' too) */
static const char *
native_arch (void)
{
  static gsize once = 0;
  static char *arch = NULL;

  if (g_once_init_enter (&once))
    {
      const char *dpkg[] = { "dpkg", "--print-architecture", NULL };
      const char *rpm[]  = { "rpm", "--eval", "%{_arch}", NULL };
      g_autofree char *out = NULL;

      if (run_command (package_manager () == PM_APT ? dpkg : rpm, &out, NULL, NULL))
        arch = g_strdup (g_strstrip (out));
      g_once_init_leave (&once, 1);
    }
  return arch;
}

static gboolean
other_arch (const char *arch)
{
  const char *native = native_arch ();

  return arch != NULL && native != NULL &&
         g_strcmp0 (arch, native) != 0 &&
         g_strcmp0 (arch, "all") != 0 && g_strcmp0 (arch, "noarch") != 0;
}

static void
sync_add (GHashTable *result,
          const char *name,
          const char *repo,
          const char *version,
          const char *installed,
          gboolean    upgradable)
{
  SyncPackage *pkg = NULL;

  if (g_hash_table_contains (result, name))
    return;
  pkg                    = g_new0 (SyncPackage, 1);
  pkg->repo              = g_strdup (repo);
  pkg->version           = g_strdup (version);
  pkg->installed_version = g_strdup (installed);
  pkg->upgradable        = upgradable;
  g_hash_table_insert (result, g_strdup (name), pkg);
}

/* APT's: apt list, "name/suite[,suite…] version arch [installed…]" (its
 * first suite the package's repository; "now" alone: installed from none) */
static GHashTable *
read_apt_packages (GCancellable *cancellable,
                   GError      **error)
{
  const char *argv[]            = { "apt", "list", NULL };
  g_autofree char *output       = NULL;
  g_auto (GStrv) lines          = NULL;
  g_autoptr (GHashTable) result = NULL;

  if (!run_command (argv, &output, cancellable, error))
    return NULL;
  result = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) sync_package_free);
  lines  = g_strsplit (output, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) parts  = g_strsplit (lines[i], " ", 4);
      g_auto (GStrv) where  = NULL;
      g_autofree char *repo = NULL;
      const char *state     = NULL;
      const char *installed = NULL;
      const char *version   = NULL;
      g_autofree char *from = NULL;
      gboolean upgradable   = FALSE;

      if (g_strv_length (parts) < 3 || strchr (parts[0], '/') == NULL || other_arch (parts[2]))
        continue;
      where   = g_strsplit (parts[0], "/", 2);
      repo    = g_strndup (where[1], strcspn (where[1], ","));
      version = parts[1];
      state   = parts[3];
      if (g_strcmp0 (repo, "now") == 0)
        continue;
      if (state != NULL && strstr (state, "upgradable from: ") != NULL)
        {
          /* (apt 2+: the version shown is the new one) */
          from       = g_strndup (strstr (state, "upgradable from: ") + strlen ("upgradable from: "),
                                  strcspn (strstr (state, "upgradable from: ") + strlen ("upgradable from: "), "],"));
          installed  = from;
          upgradable = TRUE;
        }
      else if (state != NULL && strstr (state, "upgradable to: ") != NULL)
        {
          /* (older apt: the version shown is the installed one) */
          from       = g_strndup (strstr (state, "upgradable to: ") + strlen ("upgradable to: "),
                                  strcspn (strstr (state, "upgradable to: ") + strlen ("upgradable to: "), "],"));
          installed  = version;
          version    = from;
          upgradable = TRUE;
        }
      else if (state != NULL && g_str_has_prefix (state, "[installed"))
        installed = version;
      sync_add (result, where[0], repo, version, installed, upgradable);
    }
  return g_steal_pointer (&result);
}

/* DNF's: its repositories' newest versions (from the metadata it already
 * has, not fetched again), the installed ones (rpm) and those with an
 * update */
static GHashTable *
read_dnf_packages (GCancellable *cancellable,
                   GError      **error)
{
  const char *avail[]           = { "dnf", "repoquery", "--quiet", "--available", "--latest-limit=1",
                                    "--setopt=metadata_expire=never",
                                    "--queryformat=%{name} %{repoid} %{evr} %{arch}\n", NULL };
  const char *upgrades[]        = { "dnf", "repoquery", "--quiet", "--upgrades", "--latest-limit=1",
                                    "--setopt=metadata_expire=never", "--queryformat=%{name}\n", NULL };
  g_autofree char *output       = NULL;
  g_autofree char *up_output    = NULL;
  g_auto (GStrv) lines          = NULL;
  g_autoptr (GHashTable) result = NULL;
  g_autoptr (GHashTable) local  = NULL;
  g_autoptr (GHashTable) up     = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  if (!run_command (avail, &output, cancellable, error))
    return NULL;
  local = read_local_packages (FALSE, cancellable, error);
  if (local == NULL)
    return NULL;
  if (run_command (upgrades, &up_output, cancellable, NULL))
    {
      g_auto (GStrv) names = g_strsplit (up_output, "\n", -1);

      for (guint i = 0; names[i] != NULL; i++)
        if (*g_strstrip (names[i]) != '\0')
          g_hash_table_add (up, g_strdup (names[i]));
    }

  result = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) sync_package_free);
  lines  = g_strsplit (output, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) parts = g_strsplit (g_strstrip (lines[i]), " ", 4);

      if (g_strv_length (parts) < 4 || other_arch (parts[3]))
        continue;
      sync_add (result, parts[0], parts[1], parts[2], g_hash_table_lookup (local, parts[0]),
                g_hash_table_contains (up, parts[0]));
    }
  return g_steal_pointer (&result);
}

/* An attribute's value in one of zypper's XML lines (unescaped) */
static char *
xml_attr (const char *line,
          const char *name)
{
  g_autofree char *key = g_strdup_printf (" %s=\"", name);
  const char      *at  = strstr (line, key);
  const char      *end = NULL;
  g_autofree char *raw = NULL;
  GString         *out = NULL;

  if (at == NULL)
    return NULL;
  at += strlen (key);
  end = strchr (at, '"');
  if (end == NULL)
    return NULL;
  raw = g_strndup (at, end - at);
  out = g_string_new (raw);
  g_string_replace (out, "&lt;", "<", 0);
  g_string_replace (out, "&gt;", ">", 0);
  g_string_replace (out, "&quot;", "\"", 0);
  g_string_replace (out, "&apos;", "'", 0);
  g_string_replace (out, "&amp;", "&", 0);
  return g_string_free (out, FALSE);
}

/* Zypper's: zypper search, every package of each repository (by the
 * repository's name) and the installed ones, from the metadata it already
 * has; and its list of updates */
static GHashTable *
read_zypper_packages (GCancellable *cancellable,
                      GError      **error)
{
  const char *search[]          = { "zypper", "--non-interactive", "--no-refresh", "--xmlout",
                                    "search", "--details", "--type", "package", NULL };
  const char *updates[]         = { "zypper", "--non-interactive", "--no-refresh", "--xmlout",
                                    "list-updates", "--type", "package", NULL };
  g_autofree char *output       = NULL;
  g_autofree char *up_output    = NULL;
  g_auto (GStrv) lines          = NULL;
  g_autoptr (GHashTable) result = NULL;
  g_autoptr (GHashTable) local  = NULL;
  g_autoptr (GHashTable) up     = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  if (!run_command (search, &output, cancellable, error))
    return NULL;
  local = read_local_packages (FALSE, cancellable, error);
  if (local == NULL)
    return NULL;
  if (run_command (updates, &up_output, cancellable, NULL))
    {
      g_auto (GStrv) ul = g_strsplit (up_output, "\n", -1);

      for (guint i = 0; ul[i] != NULL; i++)
        {
          g_autofree char *name = strstr (ul[i], "<update ") != NULL ? xml_attr (ul[i], "name") : NULL;

          if (name != NULL)
            g_hash_table_add (up, g_steal_pointer (&name));
        }
    }

  result = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) sync_package_free);
  lines  = g_strsplit (output, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_autofree char *name    = NULL;
      g_autofree char *edition = NULL;
      g_autofree char *repo    = NULL;
      g_autofree char *arch    = NULL;
      g_autofree char *status  = NULL;

      if (strstr (lines[i], "<solvable ") == NULL)
        continue;
      name    = xml_attr (lines[i], "name");
      edition = xml_attr (lines[i], "edition");
      repo    = xml_attr (lines[i], "repository");
      arch    = xml_attr (lines[i], "arch");
      status  = xml_attr (lines[i], "status");
      /* (the installed copy is listed as of "(System Packages)") */
      if (name == NULL || edition == NULL || repo == NULL || *repo == '\0' || *repo == '(' ||
          other_arch (arch))
        continue;
      sync_add (result, name, repo, edition, g_hash_table_lookup (local, name),
                g_hash_table_contains (up, name));
    }
  return g_steal_pointer (&result);
}

/* A copy of pacman's sync databases of the Store's own, brought up to date
 * without root as pacman-contrib's checkupdates does (fakeroot pacman -Sy
 * with a database folder of its own, the installed packages' `local` a
 * link to the system's): the system's own are only as new as the last
 * pacman -Sy, so the updates listed from them were too. At most once in
 * FRESH_SECONDS; without fakeroot, the system's are read. */
#define FRESH_SECONDS (30 * 60)

static char *
fresh_db_dir (void)
{
  return g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "pacman-db", NULL);
}

static char *
system_db_dir (void)
{
  const char *argv[]       = { "pacman-conf", "DBPath", NULL };
  g_autofree char *output  = NULL;

  if (!run_command (argv, &output, NULL, NULL) || output == NULL || *g_strstrip (output) == '\0')
    return g_strdup ("/var/lib/pacman/");
  return g_steal_pointer (&output);
}

/* The folder to read with --dbpath, or NULL for the system's */
static char *
fresh_db (gboolean refresh,
          GCancellable *cancellable)
{
  g_autofree char *dir    = fresh_db_dir ();
  g_autofree char *sync   = g_build_filename (dir, "sync", NULL);
  g_autofree char *stamp  = g_build_filename (dir, "refreshed", NULL);
  g_autofree char *fakeroot = g_find_program_in_path ("fakeroot");
  GStatBuf st             = { 0 };
  gboolean have           = g_file_test (sync, G_FILE_TEST_IS_DIR);
  gboolean stale          = g_stat (stamp, &st) != 0 || (time (NULL) - st.st_mtime) > FRESH_SECONDS;

  if (package_manager () != PM_PACMAN)
    return NULL;
  if (refresh && stale && fakeroot != NULL)
    {
      g_autofree char *system = system_db_dir ();
      g_autofree char *local  = g_build_filename (system, "local", NULL);
      g_autofree char *link   = g_build_filename (dir, "local", NULL);
      g_autofree char *from   = g_build_filename (system, "sync", NULL);
      g_autoptr (GError) local_error = NULL;
      const char *copy[]      = { "cp", "-u", "-r", "--", from, dir, NULL };
      const char *sy[]        = { fakeroot, "--", "pacman", "-Sy", "--dbpath", dir, "--logfile", "/dev/null", NULL };

      g_mkdir_with_parents (dir, 0755);
      if (!g_file_test (link, G_FILE_TEST_EXISTS))
        symlink (local, link);
      /* (the system's copy first: only what changed since is fetched) */
      run_command (copy, NULL, cancellable, NULL);
      if (run_command (sy, NULL, cancellable, &local_error))
        {
          g_file_set_contents (stamp, "", 0, NULL);
          have = TRUE;
        }
      else
        g_debug ("Could not bring the copy of the sync databases up to date: %s", local_error->message);
    }
  return have ? g_steal_pointer (&dir) : NULL;
}

/* The repositories' packages, pacman -Sl: name to (SyncPackage), the first
 * repository having one being the one pacman installs it from (APT's,
 * DNF's and Zypper's above) */
static GHashTable *
read_sync_packages (GCancellable *cancellable,
                    GError      **error)
{
  g_autofree char *dbpath      = fresh_db (FALSE, cancellable);
  const char *argv[]            = { "pacman", "-Sl", dbpath != NULL ? "--dbpath" : NULL, dbpath, NULL };
  g_autofree char *output       = NULL;
  g_auto (GStrv) lines          = NULL;
  g_autoptr (GHashTable) result = NULL;

  switch (package_manager ())
    {
    case PM_APT:
      return read_apt_packages (cancellable, error);
    case PM_DNF:
      return read_dnf_packages (cancellable, error);
    case PM_ZYPPER:
      return read_zypper_packages (cancellable, error);
    default:
      break;
    }

  if (!run_command (argv, &output, cancellable, error))
    return NULL;

  result = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) sync_package_free);
  lines  = g_strsplit (output, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) parts = g_strsplit (lines[i], " ", 4);
      SyncPackage *pkg     = NULL;

      if (g_strv_length (parts) < 3 || g_hash_table_contains (result, parts[1]))
        continue;

      pkg          = g_new0 (SyncPackage, 1);
      pkg->repo    = g_strdup (parts[0]);
      pkg->version = g_strdup (parts[2]);
      /* "[installed]", or "[installed: OLD-VERSION]" when it differs */
      if (parts[3] != NULL && g_str_has_prefix (parts[3], "[installed"))
        {
          if (g_str_has_prefix (parts[3], "[installed: "))
            pkg->installed_version = g_strndup (parts[3] + strlen ("[installed: "),
                                                strlen (parts[3]) - strlen ("[installed: ") - 1);
          else
            pkg->installed_version = g_strdup (parts[2]);
        }
      pkg->upgradable = pkg->installed_version != NULL && g_strcmp0 (pkg->installed_version, pkg->version) != 0;
      g_hash_table_insert (result, g_strdup (parts[1]), pkg);
    }

  return g_steal_pointer (&result);
}

/* The installed packages, pacman -Q (or -Qm, those of no repository: the
 * AUR's, none elsewhere): name to version (dpkg's, rpm's elsewhere) */
static GHashTable *
read_local_packages (gboolean      foreign_only,
                     GCancellable *cancellable,
                     GError      **error)
{
  const char *argv[]            = { "pacman", foreign_only ? "-Qm" : "-Q", NULL };
  const char *dpkg[]            = { "dpkg-query", "--show", "--showformat=${Package} ${Version} ${Architecture} ${db:Status-Abbrev}\n", NULL };
  const char *rpm[]             = { "rpm", "--query", "--all",
                                    "--queryformat=%{NAME} %|EPOCH?{%{EPOCH}:}|%{VERSION}-%{RELEASE} %{ARCH}\n", NULL };
  g_autofree char *output       = NULL;
  g_auto (GStrv) lines          = NULL;
  g_autoptr (GHashTable) result = NULL;
  g_autoptr (GError) local_error = NULL;
  PackageManager pm             = package_manager ();

  result = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);

  if (pm != PM_PACMAN && pm != PM_NONE)
    {
      /* (the AUR's packages here are the Arch container's: AUR Support in
       * a Container, bz-distrobox.c) */
      if (foreign_only)
        {
          if (bz_distrobox_aur_wanted ())
            {
              g_hash_table_unref (result);
              return bz_distrobox_foreign_packages (BZ_BOX_ARCH, cancellable);
            }
          return g_steal_pointer (&result);
        }
      if (!run_command (pm == PM_APT ? dpkg : rpm, &output, cancellable, error))
        return NULL;
      lines = g_strsplit (output, "\n", -1);
      for (guint i = 0; lines[i] != NULL; i++)
        {
          /* (name version arch, and dpkg's state: "ii" installed) */
          g_auto (GStrv) parts = g_strsplit (g_strstrip (lines[i]), " ", 4);

          if (g_strv_length (parts) < 3 || other_arch (parts[2]) ||
              (pm == PM_APT && (parts[3] == NULL || !g_str_has_prefix (parts[3], "ii"))))
            continue;
          g_hash_table_replace (result, g_strdup (parts[0]), g_strdup (parts[1]));
        }
      return g_steal_pointer (&result);
    }

  /* (pacman -Qm with none says so with a failure) */
  if (!run_command (argv, &output, cancellable, &local_error))
    {
      if (foreign_only && !g_cancellable_is_cancelled (cancellable))
        return g_steal_pointer (&result);
      g_propagate_error (error, g_steal_pointer (&local_error));
      return NULL;
    }

  lines = g_strsplit (output, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) parts = g_strsplit (lines[i], " ", 2);

      if (g_strv_length (parts) == 2)
        g_hash_table_insert (result, g_strdup (parts[0]), g_strdup (parts[1]));
    }

  return g_steal_pointer (&result);
}

/* pacman's comparison of two versions */
static int
vercmp (const char *a,
        const char *b)
{
  const char *argv[]      = { "vercmp", a, b, NULL };
  g_autofree char *output = NULL;

  if (a == NULL || b == NULL || !run_command (argv, &output, NULL, NULL))
    return g_strcmp0 (a, b);
  return (int) g_ascii_strtoll (output, NULL, 10);
}

/* ------------------------------------------------------------------ */
/* the AUR's list */

/*
 * The AUR's list of every package, kept as one line a package: name,
 * package base, version, description, URL. Fetched once a day, read one
 * object at a time as it arrives, so its 60 MB of JSON are never in memory
 * at once. Its popularity comes last: a search shows the most popular
 * first.
 */
enum
{
  META_NAME,
  META_BASE,
  META_VERSION,
  META_DESCRIPTION,
  META_URL,
  META_PROVIDES,   /* what it provides, names without versions, comma-separated */
  META_GUI,        /* 1: an app with a window, 0: anything else */
  META_POPULARITY,
  META_LAST
};

static char *base_name (const char *name);
static char *url_key (const char *url);
static gboolean is_forge_key (const char *key);
static void share_gui (GString *out);

static char *
aur_meta_filename (void)
{
  return g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "aur-packages-5.tsv", NULL);
}

/* The unique IDs of the entries made last, one a line: the packages of
 * the system's which are apps, the only ones the list of updates has */
static char *
app_ids_filename (void)
{
  return g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "pacman-apps.txt", NULL);
}

static void
meta_append_field (GString    *out,
                   const char *value,
                   gboolean    last)
{
  for (const char *c = value != NULL ? value : ""; *c != '\0'; c++)
    g_string_append_c (out, (*c == '\t' || *c == '\n' || *c == '\r') ? ' ' : *c);
  g_string_append_c (out, last ? '\n' : '\t');
}

/* Whether an AUR package is an app with a window, from what it depends on:
 * Pamac's Software Mode shows only the catalogue's desktop apps and leaves
 * the AUR out; the AUR has no AppStream, but a program with a window needs
 * a toolkit to draw it. Libraries, modules for languages, themes, fonts and
 * plugins are none, whatever they need. */
/* Whether a package's name says it is no app: a library, a language's
 * module, a theme, a font, a plugin */
static gboolean
not_app_name (const char *name)
{
  static const char *not_apps_prefix[] = {
    "lib", "python-", "python2-", "perl-", "ruby-", "nodejs-", "r-", "haskell-", "ocaml-",
    "lua-", "php-", "java-", "qt5-", "qt6-", "kf5-", "kf6-", "gst-", "gtk-", "gtk2-",
    "gtk3-", "gtk4-", "ttf-", "otf-", "fonts-", "linux-", "mingw-", "lib32-", "gnome-shell-extension",
    "plasma5-applets", "plasma6-applets", "kwin-", "xfce4-", "obs-", "vim-", "neovim-", "emacs-", NULL
  };
  static const char *not_apps_suffix[] = {
    "-theme", "-themes", "-icons", "-icon-theme", "-cursors", "-dkms", "-docs", "-doc",
    "-headers", "-devel", "-plugin", "-plugins", "-extension", "-fonts", "-font", "-lang", NULL
  };
  g_autofree char *down = g_ascii_strdown (name, -1);

  for (guint i = 0; not_apps_prefix[i] != NULL; i++)
    if (g_str_has_prefix (down, not_apps_prefix[i]))
      return TRUE;
  for (guint i = 0; not_apps_suffix[i] != NULL; i++)
    if (g_str_has_suffix (down, not_apps_suffix[i]))
      return TRUE;
  return FALSE;
}

/* @depends: what it needs to run and, for a build from source, to be
 * built (a toolkit linked in statically is only in the second: cc3dsfs-git
 * and SFML) */
static gboolean
is_gui_package (const char *name,
                JsonArray  *depends)
{
  static const char *toolkits[] = {
    "gtk2", "gtk3", "gtk4", "libadwaita-1", "libadwaita", "qt4", "qt5-base", "qt6-base",
    "qt5-declarative", "qt6-declarative", "webkit2gtk", "webkit2gtk-4.1", "webkitgtk-6.0",
    "tk", "fltk", "freeglut", "glfw", "zenity", "wine", "love", "godot", "hicolor-icon-theme",
    "libappindicator-gtk3", "libayatana-appindicator", "sfml", "csfml", "raylib", "allegro", NULL
  };
  static const char *toolkit_prefix[] = {
    "electron", "sdl", "wxwidgets", "wxgtk", "python-pyqt", "python-pyside", "pyside", "qt5-", "qt6-", NULL
  };
  g_autofree char *down = g_ascii_strdown (name, -1);

  if (not_app_name (name))
    return FALSE;
  if (g_str_has_suffix (down, "-appimage"))
    return TRUE;

  for (guint i = 0; depends != NULL && i < json_array_get_length (depends); i++)
    {
      const char      *spec = json_array_get_string_element (depends, i);
      g_autofree char *dep  = NULL;

      if (spec == NULL)
        continue;
      dep = g_ascii_strdown (spec, strcspn (spec, "<>=:"));
      for (guint k = 0; toolkits[k] != NULL; k++)
        if (g_strcmp0 (dep, toolkits[k]) == 0)
          return TRUE;
      for (guint k = 0; toolkit_prefix[k] != NULL; k++)
        if (g_str_has_prefix (dep, toolkit_prefix[k]))
          return TRUE;
    }
  return FALSE;
}

/* Whether only the AUR's apps are shown (the user's choice; yes when the
 * settings cannot be read) */
static gboolean
aur_apps_only (void)
{
  GSettingsSchemaSource *source      = g_settings_schema_source_get_default ();
  g_autoptr (GSettingsSchema) schema = NULL;
  g_autoptr (GSettings) settings     = NULL;

  schema = source != NULL ? g_settings_schema_source_lookup (source, APPLICATION_ID, TRUE) : NULL;
  if (schema == NULL || !g_settings_schema_has_key (schema, "aur-apps-only"))
    return TRUE;
  settings = g_settings_new (APPLICATION_ID);
  return g_settings_get_boolean (settings, "aur-apps-only");
}

/* Automatic updates' helper (data/flamingo-store-update), with automatic
 * updates on and the helper installed: updates go through it, which its
 * polkit rule lets run without a password. @aur: for AUR updates, which
 * "auto-update-aur" must allow too. NULL otherwise: pkexec, asking */
static const char *
update_helper (gboolean aur)
{
  GSettingsSchemaSource *source      = g_settings_schema_source_get_default ();
  g_autoptr (GSettingsSchema) schema = NULL;
  g_autoptr (GSettings) settings     = NULL;

  schema = source != NULL ? g_settings_schema_source_lookup (source, APPLICATION_ID, TRUE) : NULL;
  if (schema == NULL || !g_settings_schema_has_key (schema, "auto-update-aur"))
    return NULL;
  settings = g_settings_new (APPLICATION_ID);
  if (!g_settings_get_boolean (settings, "auto-update") ||
      (aur && !g_settings_get_boolean (settings, "auto-update-aur")))
    return NULL;
  return g_file_test (UPDATE_HELPER_PATH, G_FILE_TEST_IS_EXECUTABLE) ? UPDATE_HELPER_PATH : NULL;
}

static const char *
str_member (JsonObject *obj,
            const char *name)
{
  JsonNode *node = json_object_get_member (obj, name);

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
      json_node_get_value_type (node) != G_TYPE_STRING)
    return NULL;
  return json_node_get_string (node);
}

static gboolean
aur_meta_download (const char   *filename,
                   GCancellable *cancellable,
                   GError      **error)
{
  g_autoptr (SoupSession) session   = NULL;
  g_autoptr (SoupMessage) message   = NULL;
  g_autoptr (GInputStream) body     = NULL;
  g_autoptr (GZlibDecompressor) gz  = NULL;
  g_autoptr (GInputStream) stream   = NULL;
  g_autoptr (GString) object        = NULL;
  g_autoptr (GString) out           = NULL;
  g_autoptr (JsonParser) parser     = NULL;
  g_autofree char *buf              = NULL;
  g_autofree char *dir              = NULL;
  guint            depth            = 0;
  gboolean         in_string        = FALSE;
  gboolean         escaped          = FALSE;
  gssize           n                = 0;

  session = soup_session_new ();
  soup_session_set_user_agent (session, "Flamingo-Store");
  message = soup_message_new (SOUP_METHOD_GET, AUR_META);
  body    = soup_session_send (session, message, cancellable, error);
  if (body == NULL)
    return FALSE;
  if (soup_message_get_status (message) != SOUP_STATUS_OK)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s answered %u",
                   AUR_META, soup_message_get_status (message));
      return FALSE;
    }

  gz     = g_zlib_decompressor_new (G_ZLIB_COMPRESSOR_FORMAT_GZIP);
  stream = g_converter_input_stream_new (body, G_CONVERTER (gz));
  object = g_string_new (NULL);
  out    = g_string_sized_new (16 * 1024 * 1024);
  parser = json_parser_new ();
  buf    = g_malloc (64 * 1024);

  while ((n = g_input_stream_read (stream, buf, 64 * 1024, cancellable, error)) > 0)
    {
      for (gssize i = 0; i < n; i++)
        {
          char c = buf[i];

          if (depth >= 2)
            g_string_append_c (object, c);
          if (in_string)
            {
              if (escaped)
                escaped = FALSE;
              else if (c == '\\')
                escaped = TRUE;
              else if (c == '"')
                in_string = FALSE;
              continue;
            }
          if (c == '"')
            in_string = TRUE;
          else if (c == '[' || c == '{')
            {
              depth++;
              if (depth == 2)
                {
                  g_string_truncate (object, 0);
                  g_string_append_c (object, c);
                }
            }
          else if (c == ']' || c == '}')
            {
              if (depth > 0)
                depth--;
              if (depth == 1 && c == '}')
                {
                  JsonNode   *root = NULL;
                  JsonObject *pkg  = NULL;

                  if (!json_parser_load_from_data (parser, object->str, object->len, NULL))
                    continue;
                  root = json_parser_get_root (parser);
                  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
                    continue;
                  pkg = json_node_get_object (root);
                  if (str_member (pkg, "Name") == NULL)
                    continue;

                  meta_append_field (out, str_member (pkg, "Name"), FALSE);
                  meta_append_field (out, str_member (pkg, "PackageBase"), FALSE);
                  meta_append_field (out, str_member (pkg, "Version"), FALSE);
                  meta_append_field (out, str_member (pkg, "Description"), FALSE);
                  meta_append_field (out, str_member (pkg, "URL"), FALSE);
                  {
                    g_autoptr (JsonArray) deps = json_array_new ();

                    JsonNode  *prov_node = json_object_get_member (pkg, "Provides");
                    JsonArray *provides  = prov_node != NULL && JSON_NODE_HOLDS_ARRAY (prov_node)
                                               ? json_node_get_array (prov_node)
                                               : NULL;
                    g_autoptr (GString) names = g_string_new (NULL);

                    /* (what it needs to run, and to be built) */
                    for (const char *const *m = (const char *const[]) { "Depends", "MakeDepends", NULL }; *m != NULL; m++)
                      {
                        JsonNode *node = json_object_get_member (pkg, *m);

                        if (node == NULL || !JSON_NODE_HOLDS_ARRAY (node))
                          continue;
                        for (guint k = 0; k < json_array_get_length (json_node_get_array (node)); k++)
                          {
                            const char *d = json_array_get_string_element (json_node_get_array (node), k);

                            if (d != NULL)
                              json_array_add_string_element (deps, d);
                          }
                      }

                    /* (what it provides: obs-studio-browser is an obs-studio) */
                    for (guint k = 0; provides != NULL && k < json_array_get_length (provides); k++)
                      {
                        const char *spec = json_array_get_string_element (provides, k);

                        if (spec == NULL || *spec == '\0')
                          continue;
                        if (names->len > 0)
                          g_string_append_c (names, ',');
                        g_string_append_len (names, spec, strcspn (spec, "<>=:,"));
                      }
                    meta_append_field (out, names->str, FALSE);
                    meta_append_field (out, is_gui_package (str_member (pkg, "Name"), deps) ? "1" : "0", FALSE);
                  }
                  {
                    char popularity[G_ASCII_DTOSTR_BUF_SIZE];

                    g_ascii_dtostr (popularity, sizeof (popularity),
                                    json_object_get_double_member_with_default (pkg, "Popularity", 0));
                    meta_append_field (out, popularity, TRUE);
                  }
                }
            }
        }
    }
  if (n < 0)
    return FALSE;
  if (out->len == 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                           "The AUR's list of packages is empty");
      return FALSE;
    }

  share_gui (out);

  dir = g_path_get_dirname (filename);
  g_mkdir_with_parents (dir, 0755);
  return g_file_set_contents (filename, out->str, out->len, error);
}

/* The key a project's packages share: the name without -bin, -git… and,
 * for a forge, the project (cc3dsfs-bin is the app cc3dsfs-git is) */
static char *
project_key (const char *name,
             const char *url)
{
  g_autofree char *base = base_name (name);
  g_autofree char *ukey = url_key (url);

  return g_strdup_printf ("%s\t%s", base, is_forge_key (ukey) ? ukey : "");
}

/* A package of a project one of whose other packages is an app is an app
 * too: a -bin has no toolkit among what it needs when it bundles its own
 * (cc3dsfs-bin), and its -git does */
static void
share_gui (GString *out)
{
  g_autoptr (GHashTable) apps = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GString) shared  = NULL;
  g_auto (GStrv) lines        = g_strsplit (out->str, "\n", -1);
  guint promoted              = 0;

  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) f = g_strsplit (lines[i], "\t", META_LAST);

      if (g_strv_length (f) == META_LAST && g_strcmp0 (f[META_GUI], "1") == 0)
        g_hash_table_add (apps, project_key (f[META_NAME], f[META_URL]));
    }

  shared = g_string_sized_new (out->len);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) f = g_strsplit (lines[i], "\t", META_LAST);

      if (g_strv_length (f) == META_LAST && g_strcmp0 (f[META_GUI], "0") == 0 &&
          !not_app_name (f[META_NAME]))
        {
          g_autofree char *key = project_key (f[META_NAME], f[META_URL]);

          if (g_hash_table_contains (apps, key))
            {
              g_free (f[META_GUI]);
              f[META_GUI] = g_strdup ("1");
              promoted++;
            }
        }
      if (*lines[i] == '\0')
        continue;
      for (guint k = 0; f[k] != NULL; k++)
        {
          g_string_append (shared, f[k]);
          g_string_append_c (shared, f[k + 1] != NULL ? '\t' : '\n');
        }
    }
  g_debug ("AUR list: %u packages are apps as their project's others are", promoted);
  g_string_assign (out, shared->str);
}

/* The list, fetched again once it is a day old; the one there is when the
 * AUR cannot be reached. NULL when there is none. */
static GMappedFile *
aur_meta_load (GCancellable *cancellable)
{
  static GMutex    download_mutex;
  g_autofree char *filename      = aur_meta_filename ();
  g_autoptr (GError) local_error = NULL;
  GStatBuf st                    = { 0 };
  gboolean exists                = FALSE;

  /* (Arch's alone, or another system's AUR Support in a Container) */
  if (package_manager () != PM_PACMAN && !bz_distrobox_aur_wanted ())
    return NULL;

  /* (a search and the refresh can want it at once: one fetches it) */
  g_mutex_lock (&download_mutex);
  exists = g_stat (filename, &st) == 0;
  if (!exists || g_get_real_time () / G_USEC_PER_SEC - st.st_mtime > AUR_META_MAX_AGE)
    {
      if (!aur_meta_download (filename, cancellable, &local_error))
        g_warning ("Could not fetch the AUR's list of packages: %s", local_error->message);
      else
        {
          /* the list in the form of earlier builds */
          for (const char *const *old = (const char *const[]) { "aur-packages.tsv", "aur-packages-2.tsv", "aur-packages-3.tsv", "aur-packages-4.tsv", NULL };
               *old != NULL; old++)
            {
              g_autofree char *path = g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, *old, NULL);

              g_unlink (path);
            }
        }
    }
  g_mutex_unlock (&download_mutex);

  return g_mapped_file_new (filename, FALSE, NULL);
}

/* ------------------------------------------------------------------ */
/* the catalogues */

/* The package's name without the suffixes the AUR gives builds of the same
 * program: firefox-nightly-bin is firefox */
static char *
base_name (const char *name)
{
  const char *suffixes[] = { "-bin", "-git", "-appimage", "-nightly", "-beta", "-stable", "-wayland", "-electron", NULL };
  g_autofree char *base  = g_ascii_strdown (name, -1);
  gboolean again         = TRUE;

  while (again)
    {
      again = FALSE;
      for (guint i = 0; suffixes[i] != NULL; i++)
        {
          if (g_str_has_suffix (base, suffixes[i]) && strlen (base) > strlen (suffixes[i]))
            {
              base[strlen (base) - strlen (suffixes[i])] = '\0';
              again                                      = TRUE;
            }
        }
    }
  return g_steal_pointer (&base);
}

/* A name with only its letters and digits, in lower case: the same name
 * however it is written (unofficial-homestuck-collection is
 * UnofficialHomestuckCollection) */
static char *
squash (const char *name)
{
  GString *out = g_string_new (NULL);

  for (const char *c = name; c != NULL && *c != '\0'; c++)
    if (g_ascii_isalnum (*c))
      g_string_append_c (out, g_ascii_tolower (*c));
  return g_string_free (out, FALSE);
}

/* A project's address in one form: no scheme, www, query, trailing slash
 * or .git; for a forge, its owner and project only (github.com/o/r/issues
 * is github.com/o/r). NULL for none. */
static char *
url_key (const char *url)
{
  g_autofree char *down = NULL;
  char            *rest = NULL;
  char            *cut  = NULL;

  if (url == NULL || *url == '\0')
    return NULL;
  down = g_ascii_strdown (url, -1);
  rest = strstr (down, "://") != NULL ? strstr (down, "://") + 3 : down;
  if (g_str_has_prefix (rest, "www."))
    rest += 4;
  if ((cut = strpbrk (rest, "?#")) != NULL)
    *cut = '\0';
  while (*rest != '\0' && rest[strlen (rest) - 1] == '/')
    rest[strlen (rest) - 1] = '\0';
  if (g_str_has_suffix (rest, ".git"))
    rest[strlen (rest) - 4] = '\0';

  if (g_str_has_prefix (rest, "github.com/") || g_str_has_prefix (rest, "gitlab.com/") ||
      g_str_has_prefix (rest, "codeberg.org/"))
    {
      g_auto (GStrv) parts = g_strsplit (rest, "/", 4);

      if (parts[1] == NULL || parts[2] == NULL || *parts[2] == '\0')
        return NULL;   /* (an owner's page names no project) */
      return g_strdup_printf ("%s/%s/%s", parts[0], parts[1], parts[2]);
    }
  /* (a site's root alone, or a path in it) */
  return *rest != '\0' ? g_strdup (rest) : NULL;
}

static gboolean
is_forge_key (const char *key)
{
  return key != NULL && (g_str_has_prefix (key, "github.com/") || g_str_has_prefix (key, "gitlab.com/") ||
                         g_str_has_prefix (key, "codeberg.org/"));
}

/* Whether an AUR package found for @cpt by its name alone is another
 * program of the same name: its project is on a forge, and @cpt names a
 * project on one too, never that one (the Qt style darkly is not Flathub's
 * art.darkly.Darkly, which is github.com/darkly-art/darkly) */
static gboolean
forge_conflict (AsComponent *cpt,
                const char  *aur_url)
{
  g_autofree char *aur_key = url_key (aur_url);
  gboolean         forge   = FALSE;

  if (!is_forge_key (aur_key))
    return FALSE;
  for (const AsUrlKind *kind = (const AsUrlKind[]) { AS_URL_KIND_HOMEPAGE, AS_URL_KIND_VCS_BROWSER,
                                                     AS_URL_KIND_BUGTRACKER, AS_URL_KIND_CONTRIBUTE,
                                                     AS_URL_KIND_HELP, AS_URL_KIND_UNKNOWN };
       *kind != AS_URL_KIND_UNKNOWN; kind++)
    {
      g_autofree char *key = url_key (as_component_get_url (cpt, *kind));

      /* (Flathub's packaging of it says nothing of the project) */
      if (!is_forge_key (key) || g_str_has_prefix (key, "github.com/flathub/"))
        continue;
      if (g_strcmp0 (key, aur_key) == 0)
        return FALSE;
      forge = TRUE;
    }
  return forge;
}

/* The names a package of @cpt may have: its package names, the last part
 * of its ID (org.gnome.Fractal is fractal) and its name as a package name
 * (Visual Studio Code is visual-studio-code), in lower case */
static GPtrArray *
component_keys (AsComponent *cpt)
{
  GPtrArray *keys          = g_ptr_array_new_with_free_func (g_free);
  gchar    **pkgnames      = as_component_get_pkgnames (cpt);
  const char *id           = as_component_get_id (cpt);
  const char *name         = as_component_get_name (cpt);
  g_autofree char *trimmed = g_strdup (id != NULL ? id : "");
  const char *last         = NULL;

  for (guint i = 0; pkgnames != NULL && pkgnames[i] != NULL; i++)
    g_ptr_array_add (keys, g_ascii_strdown (pkgnames[i], -1));

  /* (a .desktop suffix of old IDs dropped) */
  if (g_str_has_suffix (trimmed, ".desktop"))
    trimmed[strlen (trimmed) - strlen (".desktop")] = '\0';
  last = strrchr (trimmed, '.');
  if (last != NULL && last[1] != '\0')
    g_ptr_array_add (keys, g_ascii_strdown (last + 1, -1));

  /* (the name's words joined by single dashes: Code - OSS is code-oss) */
  if (name != NULL && *name != '\0')
    {
      g_autofree char *down = g_utf8_strdown (name, -1);
      g_autoptr (GString) flat = g_string_new (NULL);

      for (const char *c = down; *c != '\0'; c++)
        {
          if (g_ascii_isalnum (*c) || (guchar) *c >= 0x80 || *c == '.' || *c == '+')
            g_string_append_c (flat, *c);
          else if (flat->len > 0 && flat->str[flat->len - 1] != '-')
            g_string_append_c (flat, '-');
        }
      while (flat->len > 0 && flat->str[flat->len - 1] == '-')
        g_string_truncate (flat, flat->len - 1);
      if (flat->len > 0)
        g_ptr_array_add (keys, g_string_free (g_steal_pointer (&flat), FALSE));
    }

  return keys;
}

/* Where the catalogue of @cpt keeps its icons: the distribution's under
 * /usr/share/swcatalog/icons/ORIGIN, a Flatpak remote's in its AppStream
 * folder */
static char *
icon_dir_for (AsComponent *cpt)
{
  const char *origin   = as_component_get_origin (cpt);
  g_autofree char *dir = NULL;

  if (origin == NULL)
    return g_strdup ("/usr/share/swcatalog/icons");

  /* (APT keeps the catalogue it fetched, and its icons, in /var/lib; the
   * older name of the folder is app-info) */
  for (const char *const *base = (const char *const[]) { "/usr/share/swcatalog/icons", "/var/lib/swcatalog/icons",
                                                          "/var/cache/swcatalog/icons", "/usr/share/app-info/icons",
                                                          "/var/lib/app-info/icons", "/var/cache/app-info/icons", NULL };
       *base != NULL; base++)
    {
      g_free (dir);
      dir = g_build_filename (*base, origin, NULL);
      if (g_file_test (dir, G_FILE_TEST_IS_DIR))
        return g_steal_pointer (&dir);
    }

  g_free (dir);
  dir = g_build_filename ("/var/lib/flatpak/appstream", origin,
                          flatpak_get_default_arch (), "active", NULL);
  return g_steal_pointer (&dir);
}

/* An app's ID as Flatpak names it: the .desktop that old catalogue IDs
 * carry dropped (com.github.wwmm.easyeffects.desktop is the Flatpak
 * com.github.wwmm.easyeffects), so a package and the Flatpak share one
 * listing */
static char *
plain_app_id (const char *id)
{
  if (id == NULL)
    return NULL;
  if (g_str_has_suffix (id, ".desktop") && strlen (id) > strlen (".desktop"))
    return g_strndup (id, strlen (id) - strlen (".desktop"));
  return g_strdup (id);
}

static gboolean
is_flatpak_component (AsComponent *cpt)
{
  return as_component_get_bundle (cpt, AS_BUNDLE_KIND_FLATPAK) != NULL;
}

static char *
name_key (AsComponent *cpt)
{
  const char *name = as_component_get_name (cpt);

  return name != NULL && *name != '\0' ? g_utf8_casefold (name, -1) : NULL;
}

/* The Flatpak of the app a distribution's catalogue names otherwise
 * (Arch's discord.desktop is Flathub's com.discordapp.Discord): one of the
 * same name whose project address is the same, or, when the distribution's
 * gives none, whose ID ends in the package's name. NULL when its ID is
 * already a Flatpak's, or none is sure. */
static AsComponent *
flatpak_twin (AsComponent *cpt,
              const char  *pkgname,
              GHashTable  *flatpak_ids,
              GHashTable  *flatpak_by_name)
{
  g_autofree char *id       = plain_app_id (as_component_get_id (cpt));
  g_autofree char *nkey     = name_key (cpt);
  g_autofree char *home     = url_key (as_component_get_url (cpt, AS_URL_KIND_HOMEPAGE));
  g_autofree char *pkg_flat = squash (pkgname);
  GPtrArray       *same     = NULL;

  if (is_flatpak_component (cpt) || id == NULL || g_hash_table_contains (flatpak_ids, id) || nkey == NULL)
    return NULL;
  same = g_hash_table_lookup (flatpak_by_name, nkey);
  for (guint i = 0; same != NULL && i < same->len; i++)
    {
      AsComponent     *fp      = g_ptr_array_index (same, i);
      g_autofree char *fp_home = url_key (as_component_get_url (fp, AS_URL_KIND_HOMEPAGE));
      g_autofree char *fp_id   = plain_app_id (as_component_get_id (fp));
      const char      *last    = fp_id != NULL ? strrchr (fp_id, '.') : NULL;
      g_autofree char *last_flat = squash (last != NULL ? last + 1 : fp_id);

      if (home != NULL && fp_home != NULL)
        {
          if (g_strcmp0 (home, fp_home) == 0)
            return fp;
        }
      else if (home == NULL && *pkg_flat != '\0' && g_strcmp0 (pkg_flat, last_flat) == 0)
        return fp;
    }
  return NULL;
}

/* ------------------------------------------------------------------ */
/* icons of installed packages */

/* What pacman recorded @name @version installed, relative to /: its local
 * database's files list (no command run for each package) */
static GPtrArray *
installed_files (const char *name,
                 const char *version)
{
  g_autofree char *path     = g_strdup_printf ("/var/lib/pacman/local/%s-%s/files", name, version);
  g_autofree char *contents = NULL;
  g_auto (GStrv) lines      = NULL;
  GPtrArray       *files    = NULL;
  gboolean         in_files = FALSE;

  /* (dpkg's and rpm's lists: whole paths, one a line) */
  if (package_manager () != PM_PACMAN)
    {
      const char *dpkg[] = { "dpkg-query", "--listfiles", name, NULL };
      const char *rpm[]  = { "rpm", "--query", "--list", name, NULL };

      if (!run_command (package_manager () == PM_APT ? dpkg : rpm, &contents, NULL, NULL))
        return NULL;
      files = g_ptr_array_new_with_free_func (g_free);
      lines = g_strsplit (contents, "\n", -1);
      for (guint i = 0; lines[i] != NULL; i++)
        /* (relative, as pacman's are) */
        if (lines[i][0] == '/' && lines[i][1] != '\0' && !g_file_test (lines[i], G_FILE_TEST_IS_DIR))
          g_ptr_array_add (files, g_strdup (lines[i] + 1));
      return files;
    }

  if (!g_file_get_contents (path, &contents, NULL, NULL))
    return NULL;
  files = g_ptr_array_new_with_free_func (g_free);
  lines = g_strsplit (contents, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      if (lines[i][0] == '%')
        in_files = g_strcmp0 (lines[i], "%FILES%") == 0;
      else if (in_files && lines[i][0] != '\0' && !g_str_has_suffix (lines[i], "/"))
        g_ptr_array_add (files, g_strdup (lines[i]));
    }
  return files;
}

/* How good a file is as the icon @icon: a scalable one, then the biggest;
 * -1 for none of it */
static int
icon_file_score (const char *file,
                 const char *icon)
{
  g_autofree char *base  = g_path_get_basename (file);
  g_autofree char *svg   = g_strconcat (icon, ".svg", NULL);
  g_autofree char *png   = g_strconcat (icon, ".png", NULL);
  const char      *sizes = NULL;

  if (g_strcmp0 (base, svg) != 0 && g_strcmp0 (base, png) != 0)
    return -1;
  if (g_str_has_prefix (file, "usr/share/pixmaps/"))
    return 1;
  if (!g_str_has_prefix (file, "usr/share/icons/") || strstr (file, "/apps/") == NULL ||
      strstr (file, "symbolic") != NULL)
    return -1;
  if (strstr (file, "/scalable/") != NULL)
    return 10000;
  /* (…/hicolor/256x256/apps/x.png, …/hicolor/256x256@2/apps/x.png) */
  for (const char *c = file; c != NULL && *c != '\0'; c++)
    if (*c == '/' && g_ascii_isdigit (c[1]))
      {
        sizes = c + 1;
        break;
      }
  return sizes != NULL ? 2 + (int) g_ascii_strtoll (sizes, NULL, 10) : 2;
}

/* The icon an installed package's app shows: the one its .desktop file
 * names, from the package's own files, else from the icon theme it
 * installed it into. NULL for none. */
static char *
installed_icon (const char *name,
                const char *version)
{
  g_autoptr (GPtrArray) files = installed_files (name, version);
  g_autofree char *wanted     = squash (name);
  g_autofree char *icon       = NULL;
  g_autofree char *best       = NULL;
  int              best_score = -1;

  if (files == NULL)
    return NULL;

  /* the .desktop file of the app: the one named after the package, else
   * the first one shown in menus */
  for (guint pass = 0; pass < 2 && icon == NULL; pass++)
    for (guint i = 0; i < files->len && icon == NULL; i++)
      {
        const char      *file      = g_ptr_array_index (files, i);
        g_autofree char *full      = NULL;
        g_autofree char *base      = NULL;
        g_autofree char *base_flat = NULL;
        g_autoptr (GKeyFile) desktop = NULL;

        if (!g_str_has_prefix (file, "usr/share/applications/") || !g_str_has_suffix (file, ".desktop"))
          continue;
        base = g_path_get_basename (file);
        base[strlen (base) - strlen (".desktop")] = '\0';
        base_flat = squash (strrchr (base, '.') != NULL ? strrchr (base, '.') + 1 : base);
        if (pass == 0 && strstr (wanted, base_flat) == NULL && strstr (base_flat, wanted) == NULL)
          continue;

        full    = g_strconcat ("/", file, NULL);
        desktop = g_key_file_new ();
        if (!g_key_file_load_from_file (desktop, full, G_KEY_FILE_NONE, NULL) ||
            g_key_file_get_boolean (desktop, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NO_DISPLAY, NULL))
          continue;
        icon = g_key_file_get_string (desktop, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_ICON, NULL);
        if (icon != NULL && *icon == '\0')
          g_clear_pointer (&icon, g_free);
      }
  if (icon == NULL)
    return NULL;

  /* (a path of its own) */
  if (g_path_is_absolute (icon))
    return g_file_test (icon, G_FILE_TEST_IS_REGULAR) ? g_steal_pointer (&icon) : NULL;

  for (guint i = 0; i < files->len; i++)
    {
      const char *file  = g_ptr_array_index (files, i);
      int         score = icon_file_score (file, icon);

      if (score > best_score)
        {
          g_free (best);
          best       = g_strconcat ("/", file, NULL);
          best_score = score;
        }
    }
  if (best != NULL && g_file_test (best, G_FILE_TEST_IS_REGULAR))
    return g_steal_pointer (&best);

  /* (an icon another package installed: the theme's) */
  for (const char *const *dir = (const char *const[]) { "scalable", "512x512", "256x256", "128x128",
                                                        "96x96", "64x64", "48x48", NULL };
       *dir != NULL; dir++)
    for (const char *const *ext = (const char *const[]) { "svg", "png", NULL }; *ext != NULL; ext++)
      {
        g_autofree char *path = g_strdup_printf ("/usr/share/icons/hicolor/%s/apps/%s.%s", *dir, icon, *ext);

        if (g_file_test (path, G_FILE_TEST_IS_REGULAR))
          return g_steal_pointer (&path);
      }
  for (const char *const *ext = (const char *const[]) { "svg", "png", NULL }; *ext != NULL; ext++)
    {
      g_autofree char *path = g_strdup_printf ("/usr/share/pixmaps/%s.%s", icon, *ext);

      if (g_file_test (path, G_FILE_TEST_IS_REGULAR))
        return g_steal_pointer (&path);
    }
  return NULL;
}

/* An entry no catalogue gave an icon: its installed package's */
static void
set_installed_icon (BzEntry    *entry,
                    const char *name,
                    const char *version)
{
  g_autofree char *path            = NULL;
  g_autofree char *module_dir      = NULL;
  g_autofree char *hash            = NULL;
  g_autofree char *cache_name      = NULL;
  g_autoptr (GFile) source         = NULL;
  g_autoptr (GFile) cache_into     = NULL;
  g_autoptr (BzAsyncTexture) image = NULL;

  if (bz_entry_get_icon_paintable (entry) != NULL || (path = installed_icon (name, version)) == NULL)
    return;
  module_dir = bz_dup_module_dir ();
  hash       = g_compute_checksum_for_string (G_CHECKSUM_MD5, path, -1);
  cache_name = g_strdup_printf ("installed-icon-%s%s", hash, g_str_has_suffix (path, ".svg") ? ".svg" : ".png");
  source     = g_file_new_for_path (path);
  cache_into = g_file_new_build_filename (module_dir, bz_entry_get_unique_id_checksum (entry), cache_name, NULL);
  image      = bz_async_texture_new_lazy (source, cache_into);
  g_object_set (entry, "icon-paintable", image, NULL);
}

/* ------------------------------------------------------------------ */
/* AppImages in ~/Applications */

/* An AppImage: named so, or an ELF program with the AppImage mark */
static gboolean
is_appimage_file (const char *path)
{
  g_autofree char *down = g_ascii_strdown (path, -1);
  guchar head[11]       = { 0 };
  FILE  *f              = NULL;
  gboolean marked       = FALSE;

  if (!g_file_test (path, G_FILE_TEST_IS_REGULAR))
    return FALSE;
  if (g_str_has_suffix (down, ".appimage"))
    return TRUE;
  if ((f = fopen (path, "rb")) == NULL)
    return FALSE;
  marked = fread (head, 1, sizeof head, f) == sizeof head &&
           memcmp (head, "\177ELF", 4) == 0 && head[8] == 'A' && head[9] == 'I' &&
           (head[10] == 1 || head[10] == 2);
  fclose (f);
  return marked;
}

/* The menu entry Flamingo Files (or Teku) made when it installed @path:
 * teku-*.desktop with X-Teku-AppImage=@path; NULL when there is none */
static char *
appimage_menu_entry (const char *path)
{
  g_autofree char *menu   = g_build_filename (g_get_user_data_dir (), "applications", NULL);
  g_autoptr (GDir) dir    = g_dir_open (menu, 0, NULL);
  g_autofree char *marker = g_strdup_printf ("X-Teku-AppImage=%s\n", path);
  const char *name        = NULL;

  while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
    {
      g_autofree char *file = NULL;
      g_autofree char *text = NULL;

      if (!g_str_has_prefix (name, "teku-") || !g_str_has_suffix (name, ".desktop"))
        continue;
      file = g_build_filename (menu, name, NULL);
      if (g_file_get_contents (file, &text, NULL, NULL) && strstr (text, marker) != NULL)
        return g_steal_pointer (&file);
    }
  return NULL;
}

/* A readable name from an AppImage's file name: "Artcraft Launcher" for
 * artcraft-launcher-0.20.9-linux-x86_64.AppImage (the version, the system
 * and the machine left out) */
static char *
appimage_title (const char *file)
{
  static const char *drop[] = { "linux", "x86", "x86_64", "amd64", "x64", "arm64", "aarch64",
                                "armhf", "i386", "i686", "appimage", "glibc", "gnu", NULL };
  g_autofree char *stem     = g_strdup (file);
  g_autoptr (GString) title = g_string_new (NULL);
  char  *dot                = NULL;
  g_auto (GStrv) words      = NULL;

  if ((dot = strrchr (stem, '.')) != NULL && g_ascii_strcasecmp (dot, ".appimage") == 0)
    *dot = '\0';
  words = g_regex_split_simple ("[-_ ]+", stem, 0, 0);
  for (guint i = 0; words[i] != NULL; i++)
    {
      g_autofree char *down = g_ascii_strdown (words[i], -1);

      if (*down == '\0' || g_strv_contains (drop, down))
        continue;
      /* (from the version on, nothing more of the name) */
      if (g_ascii_isdigit (down[0]) || (down[0] == 'v' && g_ascii_isdigit (down[1])))
        break;
      if (title->len > 0)
        g_string_append_c (title, ' ');
      g_string_append_c (title, g_ascii_toupper (words[i][0]));
      g_string_append (title, words[i] + 1);
    }
  return title->len > 0 ? g_string_free (g_steal_pointer (&title), FALSE) : g_strdup (stem);
}

/* The AppImages' file names (not paths) in ~/Applications */
static GPtrArray *
list_appimages (void)
{
  g_autofree char *apps  = bz_appimage_dir ();
  g_autoptr (GDir) dir   = g_dir_open (apps, 0, NULL);
  GPtrArray  *out        = g_ptr_array_new_with_free_func (g_free);
  const char *name       = NULL;

  g_autoptr (GPtrArray) tracked = bz_github_apps_load ();
  g_autoptr (GHashTable) theirs = g_hash_table_new (g_str_hash, g_str_equal);

  /* (the ones from a GitHub repository are listed as that) */
  for (guint i = 0; i < tracked->len; i++)
    {
      BzGithubApp *app = g_ptr_array_index (tracked, i);

      if (app->kind == BZ_GITHUB_KIND_APPIMAGE && app->installed != NULL)
        g_hash_table_add (theirs, app->installed);
    }
  while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
    {
      g_autofree char *path = g_build_filename (apps, name, NULL);

      if (*name != '.' && is_appimage_file (path) && !g_hash_table_contains (theirs, path))
        g_ptr_array_add (out, g_strdup (name));
    }
  return out;
}

/* ------------------------------------------------------------------ */
/* entries */

static BzEntry *
make_entry (const char  *repo,
            const char  *name,
            const char  *base,
            const char  *version,
            AsComponent *cpt,
            const char  *description,
            const char  *url)
{
  g_autofree char *plain_id         = NULL;
  g_autoptr (BzPacmanEntry) entry   = NULL;
  g_autofree char *unique_id        = NULL;
  g_autofree char *checksum         = NULL;
  g_autofree char *module_dir       = NULL;
  g_autoptr (GError) local_error    = NULL;
  const char      *id               = NULL;

  entry     = bz_pacman_entry_new (repo, name, base, version);
  /* (a catalogue's app is an app; the callers say for the others) */
  bz_pacman_entry_set_gui (entry, cpt != NULL);
  unique_id = bz_pacman_format_unique (repo, name);
  checksum  = g_compute_checksum_for_string (G_CHECKSUM_MD5, unique_id, -1);

  if (cpt != NULL)
    {
      g_autofree char *icon_dir = icon_dir_for (cpt);

      plain_id   = plain_app_id (as_component_get_id (cpt));
      id         = plain_id;
      module_dir = bz_dup_module_dir ();
      if (!bz_appstream_parser_populate_entry (BZ_ENTRY (entry), cpt, icon_dir, repo, module_dir,
                                               checksum, id, BZ_ENTRY_KIND_APPLICATION, &local_error))
        {
          g_debug ("%s: %s", name, local_error->message);
          return NULL;
        }
    }
  else
    {
      /* a package of no app the catalogues know: its own, its name made
       * readable for the AUR's */
      g_autofree char *title = g_strcmp0 (repo, BZ_PACMAN_AUR_REPO) == 0
                                   ? bz_pacman_clean_title (name, url, description)
                                   : g_strdup (name);

      /* (the AUR's -bin, -git… builds of one program share its ID, so one
       * listing holds them all with its source menu) */
      plain_id = g_strcmp0 (repo, BZ_PACMAN_AUR_REPO) == 0 ? bz_pacman_strip_variant (name) : g_strdup (name);
      id       = plain_id;
      g_object_set (entry,
                    "title", title,
                    "description", description,
                    "url", url,
                    NULL);
    }

  g_object_set (entry,
                "kinds", BZ_ENTRY_KIND_APPLICATION,
                "id", id,
                "unique-id", unique_id,
                "unique-id-checksum", checksum,
                "remote-repo-name", repo,
                "searchable", TRUE,
                "reinstallable", TRUE,
                NULL);

  return BZ_ENTRY (g_steal_pointer (&entry));
}

/* An AppImage in ~/Applications (@file, its name there), as an installed
 * app: named and drawn as the menu entry Flamingo Files made for it says,
 * else by its file's name */
static BzEntry *
appimage_entry (const char *file)
{
  g_autofree char *apps = bz_appimage_dir ();
  g_autofree char *path      = g_build_filename (apps, file, NULL);
  g_autofree char *menu      = appimage_menu_entry (path);
  g_autoptr (GKeyFile) keys  = g_key_file_new ();
  g_autofree char *title     = NULL;
  g_autofree char *icon      = NULL;
  g_autofree char *plain     = NULL;
  g_autofree char *id        = NULL;
  BzEntry         *entry     = NULL;

  if (menu != NULL && g_key_file_load_from_file (keys, menu, G_KEY_FILE_NONE, NULL))
    {
      title = g_key_file_get_locale_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NAME, NULL, NULL);
      icon  = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_ICON, NULL);
    }
  if (title == NULL || *title == '\0')
    {
      g_free (title);
      title = appimage_title (file);
    }
  entry = make_entry (BZ_PACMAN_APPIMAGE_REPO, file, file, NULL, NULL,
                      _ ("An AppImage in your Applications folder"), NULL);
  if (entry == NULL)
    return NULL;
  plain = g_ascii_strdown (title, -1);
  g_strdelimit (plain, " ", '-');
  id = g_strconcat ("appimage-", plain, NULL);
  {
    GStatBuf st;

    if (g_stat (path, &st) == 0)
      g_object_set (entry, "size", (guint64) st.st_size, "installed-size", (guint64) st.st_size, NULL);
  }
  g_object_set (entry,
                "title", title,
                "id", id,
                "reinstallable", FALSE,
                "searchable", FALSE,
                NULL);
  bz_pacman_entry_set_gui (BZ_PACMAN_ENTRY (entry), TRUE);
  if (icon != NULL && g_path_is_absolute (icon) && g_file_test (icon, G_FILE_TEST_IS_REGULAR))
    {
      g_autofree char *module_dir      = bz_dup_module_dir ();
      g_autofree char *hash            = g_compute_checksum_for_string (G_CHECKSUM_MD5, icon, -1);
      g_autofree char *cache_name      = g_strdup_printf ("appimage-icon-%s%s", hash, g_str_has_suffix (icon, ".svg") ? ".svg" : ".png");
      g_autoptr (GFile) source         = g_file_new_for_path (icon);
      g_autoptr (GFile) cache_into     = g_file_new_build_filename (module_dir, bz_entry_get_unique_id_checksum (entry), cache_name, NULL);
      g_autoptr (BzAsyncTexture) image = bz_async_texture_new_lazy (source, cache_into);

      g_object_set (entry, "icon-paintable", image, NULL);
    }
  return entry;
}

/* The AppImages in ~/Applications, as installed apps */
/* An app installed from a GitHub repository, as an installed app: its
 * repository's name and description, the picture it was given */
static BzEntry *
github_entry (const BzGithubApp *app)
{
  g_autofree char *key   = bz_github_app_key (app);
  g_autofree char *id    = NULL;
  g_autofree char *about = NULL;
  g_autofree char *title = NULL;
  BzEntry         *entry = NULL;

  about = app->description != NULL     ? g_strdup (app->description)
          : bz_github_app_is_local (app) ? g_strdup (_ ("Installed from a file on this computer"))
                                         : g_strdup_printf (_ ("%s’s %s, from GitHub"), app->owner, app->repo);
  entry = make_entry (BZ_PACMAN_GITHUB_REPO, key, key, app->tag, NULL, about, app->html_url);
  if (entry == NULL)
    return NULL;
  id    = g_strdup_printf ("github-%s", key);
  g_strdelimit (id, "/", '-');
  title = g_strdup (app->title != NULL ? app->title : app->repo);
  g_object_set (entry,
                "title", title,
                "id", id,
                "reinstallable", FALSE,
                "searchable", FALSE,
                NULL);
  bz_pacman_entry_set_gui (BZ_PACMAN_ENTRY (entry), TRUE);
  if (app->kind == BZ_GITHUB_KIND_APPIMAGE && app->installed != NULL)
    {
      GStatBuf st;

      if (g_stat (app->installed, &st) == 0)
        g_object_set (entry, "size", (guint64) st.st_size, "installed-size", (guint64) st.st_size, NULL);
    }
  g_object_set_data_full (G_OBJECT (entry), "flamingo-github-kind",
                          g_strdup (bz_github_kind_label (app->kind)), g_free);
  if (app->icon != NULL && g_path_is_absolute (app->icon) && g_file_test (app->icon, G_FILE_TEST_IS_REGULAR))
    {
      g_autofree char *module_dir      = bz_dup_module_dir ();
      g_autofree char *hash            = g_compute_checksum_for_string (G_CHECKSUM_MD5, app->icon, -1);
      g_autofree char *cache_name      = g_strdup_printf ("github-icon-%s%s", hash, g_str_has_suffix (app->icon, ".svg") ? ".svg" : ".png");
      g_autoptr (GFile) source         = g_file_new_for_path (app->icon);
      g_autoptr (GFile) cache_into     = g_file_new_build_filename (module_dir, bz_entry_get_unique_id_checksum (entry), cache_name, NULL);
      g_autoptr (BzAsyncTexture) image = bz_async_texture_new_lazy (source, cache_into);

      g_object_set (entry, "icon-paintable", image, NULL);
    }
  return entry;
}

static BzGithubRelease *
github_release_copy (const BzGithubRelease *r)
{
  BzGithubRelease *c = g_new0 (BzGithubRelease, 1);

  c->owner       = g_strdup (r->owner);
  c->repo        = g_strdup (r->repo);
  c->tag         = g_strdup (r->tag);
  c->name        = g_strdup (r->name);
  c->prerelease  = r->prerelease;
  c->description = g_strdup (r->description);
  c->html_url    = g_strdup (r->html_url);
  c->avatar_url  = g_strdup (r->avatar_url);
  c->assets      = g_ptr_array_new_with_free_func ((GDestroyNotify) bz_github_asset_free);
  for (guint i = 0; r->assets != NULL && i < r->assets->len; i++)
    {
      const BzGithubAsset *a = g_ptr_array_index (r->assets, i);
      BzGithubAsset       *b = g_new0 (BzGithubAsset, 1);

      b->name   = g_strdup (a->name);
      b->url    = g_strdup (a->url);
      b->sha256 = g_strdup (a->sha256);
      b->size   = a->size;
      b->kind   = a->kind;
      g_ptr_array_add (c->assets, b);
    }
  return c;
}

static void
add_github_entries (GPtrArray *entries)
{
  g_autoptr (GPtrArray) apps = bz_github_apps_load ();

  for (guint i = 0; i < apps->len; i++)
    {
      BzEntry *entry = github_entry (g_ptr_array_index (apps, i));

      if (entry != NULL)
        g_ptr_array_add (entries, entry);
    }
}

static void
add_appimage_entries (GPtrArray *entries)
{
  g_autoptr (GPtrArray) files = list_appimages ();

  for (guint i = 0; i < files->len; i++)
    {
      BzEntry *entry = appimage_entry (g_ptr_array_index (files, i));

      if (entry != NULL)
        g_ptr_array_add (entries, entry);
    }
}

/* A snap (bz-snap.c), as an entry: the Snap Store's name, description,
 * icon and screenshots; its AppStream ID when it gives one, so it joins
 * the listing of the same app's Flatpak or package */
static BzEntry *
snap_entry (const BzSnap *snap)
{
  g_autofree char *id          = NULL;
  g_autofree char *markup      = bz_snap_description_markup (snap->description);
  g_autofree char *module_dir  = bz_dup_module_dir ();
  g_autofree char *tokens      = NULL;
  BzEntry         *entry       = NULL;

  entry = make_entry (BZ_PACMAN_SNAP_REPO, snap->name, snap->name, snap->version, NULL,
                      snap->summary != NULL ? snap->summary : snap->name,
                      snap->website != NULL ? snap->website : snap->store_url);
  if (entry == NULL)
    return NULL;
  id     = snap->common_id != NULL ? plain_app_id (snap->common_id) : g_strconcat ("snap:", snap->name, NULL);
  tokens = g_strdup_printf ("%s %s", snap->name, snap->summary != NULL ? snap->summary : "");
  g_object_set (entry,
                "id", id,
                "title", snap->title != NULL ? snap->title : snap->name,
                "search-tokens", tokens,
                NULL);
  if (markup != NULL)
    g_object_set (entry, "long-description", markup, NULL);
  if (snap->publisher != NULL)
    g_object_set (entry, "developer", snap->publisher, NULL);
  if (snap->license != NULL)
    g_object_set (entry, "project-license", snap->license, NULL);
  if (snap->size > 0)
    g_object_set (entry, "size", snap->size, NULL);
  /* (a store's search finds programs; installed, whether it has a menu
   * entry says) */
  bz_pacman_entry_set_gui (BZ_PACMAN_ENTRY (entry), TRUE);

  if (snap->icon != NULL)
    {
      g_autofree char *hash            = g_compute_checksum_for_string (G_CHECKSUM_MD5, snap->icon, -1);
      g_autofree char *cache_name      = g_strdup_printf ("snap-icon-%s%s", hash, g_str_has_suffix (snap->icon, ".svg") ? ".svg" : ".png");
      g_autoptr (GFile) source         = g_path_is_absolute (snap->icon) ? g_file_new_for_path (snap->icon)
                                                                         : g_file_new_for_uri (snap->icon);
      g_autoptr (GFile) cache_into     = g_file_new_build_filename (module_dir, bz_entry_get_unique_id_checksum (entry), cache_name, NULL);
      g_autoptr (BzAsyncTexture) image = bz_async_texture_new_lazy (source, cache_into);

      g_object_set (entry, "icon-paintable", image, NULL);
    }
  if (snap->screenshots != NULL && snap->screenshots->len > 0)
    {
      g_autoptr (GListStore) shots    = g_list_store_new (BZ_TYPE_ASYNC_TEXTURE);
      g_autoptr (GListStore) captions = g_list_store_new (GTK_TYPE_STRING_OBJECT);

      for (guint i = 0; i < snap->screenshots->len && i < 8; i++)
        {
          const char      *url             = g_ptr_array_index (snap->screenshots, i);
          g_autofree char *cache_name      = g_strdup_printf ("snap-screenshot-%u", i);
          g_autoptr (GFile) source         = g_file_new_for_uri (url);
          g_autoptr (GFile) cache_into     = g_file_new_build_filename (module_dir, bz_entry_get_unique_id_checksum (entry), cache_name, NULL);
          g_autoptr (BzAsyncTexture) image = bz_async_texture_new_lazy (source, cache_into);
          g_autoptr (GtkStringObject) none = gtk_string_object_new ("");

          g_list_store_append (shots, image);
          g_list_store_append (captions, none);
        }
      g_object_set (entry,
                    "screenshot-paintables", shots,
                    "screenshot-captions", captions,
                    NULL);
      {
        g_autoptr (GObject) first = g_list_model_get_item (G_LIST_MODEL (shots), 0);

        g_object_set (entry, "thumbnail-paintable", first, NULL);
      }
    }
  return entry;
}

/* The installed snaps, as entries (Snap Support on) */
static void
add_snap_entries (GPtrArray    *entries,
                  GCancellable *cancellable)
{
  g_autoptr (GError) local_error = NULL;
  g_autoptr (GPtrArray) snaps    = NULL;

  if (!bz_snap_wanted ())
    return;
  snaps = bz_snap_list_installed (cancellable, &local_error);
  if (snaps == NULL)
    {
      g_warning ("snaps: %s", local_error->message);
      return;
    }
  for (guint i = 0; i < snaps->len; i++)
    {
      const BzSnap *snap  = g_ptr_array_index (snaps, i);
      BzEntry      *entry = snap_entry (snap);

      if (entry == NULL)
        continue;
      bz_pacman_entry_set_gui (BZ_PACMAN_ENTRY (entry), snap->gui);
      g_object_set (entry, "installed-size", snap->size, NULL);
      g_ptr_array_add (entries, entry);
    }
}

static void
send_notif_all (BzPacmanInstance      *self,
                BzBackendNotification *notif)
{
  g_autoptr (GPtrArray) channels = NULL;

  channels = g_ptr_array_new_with_free_func (dex_unref);
  g_mutex_lock (&self->notif_mutex);
  for (guint i = 0; i < self->notif_channels->len; i++)
    g_ptr_array_add (channels, dex_ref (g_ptr_array_index (self->notif_channels, i)));
  g_mutex_unlock (&self->notif_mutex);

  /* (in order: each is queued before the next is sent) */
  for (guint i = 0; i < channels->len; i++)
    {
      DexChannel *channel = g_ptr_array_index (channels, i);

      if (dex_channel_can_send (channel))
        dex_await (dex_channel_send (channel, dex_future_new_for_object (notif)), NULL);
    }
}

/* ------------------------------------------------------------------ */
/* ~/Applications, watched */

typedef struct
{
  BzPacmanInstance *self;
  GPtrArray        *ids;
} AppImagesAdded;

/* (told once the entries are in the store's cache, which the notification
 * of each is read back from) */
static gboolean
appimages_installed (gpointer user_data)
{
  AppImagesAdded *added = user_data;

  for (guint i = 0; i < added->ids->len; i++)
    {
      g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

      bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_INSTALL_DONE);
      bz_backend_notification_set_unique_id (notif, g_ptr_array_index (added->ids, i));
      bz_backend_notification_set_version (notif, "");
      send_notif_all (added->self, notif);
    }
  g_object_unref (added->self);
  g_ptr_array_unref (added->ids);
  g_free (added);
  return G_SOURCE_REMOVE;
}

/* What changed in ~/Applications since it was last looked at: the new
 * AppImages become entries, installed; those gone, removed */
static gboolean
appimages_rescan (gpointer user_data)
{
  BzPacmanInstance *self      = user_data;
  g_autoptr (GPtrArray) files = list_appimages ();
  g_autoptr (GHashTable) now  = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GPtrArray) fresh = g_ptr_array_new_with_free_func (g_object_unref);
  GHashTableIter iter;
  gpointer       key = NULL;

  self->appimage_scan = 0;
  for (guint i = 0; i < files->len; i++)
    {
      const char *file = g_ptr_array_index (files, i);

      g_hash_table_add (now, g_strdup (file));
      if (!g_hash_table_contains (self->appimages, file))
        {
          BzEntry *entry = appimage_entry (file);

          if (entry != NULL)
            g_ptr_array_add (fresh, entry);
        }
    }
  g_hash_table_iter_init (&iter, self->appimages);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (!g_hash_table_contains (now, key))
      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();
        g_autofree char *unique_id              = bz_pacman_format_unique (BZ_PACMAN_APPIMAGE_REPO, key);

        bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REMOVE_DONE);
        bz_backend_notification_set_unique_id (notif, unique_id);
        send_notif_all (self, notif);
      }
  if (fresh->len > 0)
    {
      AppImagesAdded *added = g_new0 (AppImagesAdded, 1);

      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

        bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_TELL_INCOMING);
        bz_backend_notification_set_n_incoming (notif, fresh->len);
        send_notif_all (self, notif);
      }
      added->self = g_object_ref (self);
      added->ids  = g_ptr_array_new_with_free_func (g_free);
      for (guint i = 0; i < fresh->len; i++)
        {
          g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

          bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REPLACE_ENTRY);
          bz_backend_notification_set_entry (notif, g_ptr_array_index (fresh, i));
          send_notif_all (self, notif);
          g_ptr_array_add (added->ids, g_strdup (bz_entry_get_unique_id (g_ptr_array_index (fresh, i))));
        }
      g_timeout_add (1500, appimages_installed, added);
    }
  g_hash_table_remove_all (self->appimages);
  g_hash_table_iter_init (&iter, now);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    g_hash_table_add (self->appimages, g_strdup (key));
  return G_SOURCE_REMOVE;
}

static void
appimages_changed (GFileMonitor     *monitor,
                   GFile            *file,
                   GFile            *other,
                   GFileMonitorEvent event,
                   BzPacmanInstance *self)
{
  /* (a copy writes for a while: looked at once it has settled) */
  if (self->appimage_scan != 0)
    g_source_remove (self->appimage_scan);
  self->appimage_scan = g_timeout_add (1000, appimages_rescan, self);
}

/* The packages installed from a file (pacman -U: Flamingo Files' and
 * Flamingo Store's own releases), which no repository and not the AUR has:
 * listed by the app description each installed (usr/share/metainfo), so
 * an app's page, and App Details in the desktop's menus, find them. As
 * the AUR's in their unique ID, as pacman's list of what is installed
 * calls every package of no repository; not reinstallable (there is
 * nothing to get it from) */
static void
add_local_entries (GPtrArray  *entries,
                   GHashTable *foreign,
                   GHashTable *sync)
{
  g_autoptr (GHashTable) listed = g_hash_table_new (g_str_hash, g_str_equal);
  GHashTableIter iter;
  gpointer       key   = NULL;
  gpointer       value = NULL;

  g_autoptr (GPtrArray) github = NULL;

  if (package_manager () != PM_PACMAN)
    return;
  for (guint i = 0; i < entries->len; i++)
    g_hash_table_add (listed, (gpointer) bz_pacman_entry_get_name (BZ_PACMAN_ENTRY (g_ptr_array_index (entries, i))));
  /* (nor one the Store installed itself, from a GitHub release or a file:
   * that app has its own listing, add_github_entries; Transmogrify was
   * listed twice, 2026-12-21) */
  github = bz_github_apps_load ();
  for (guint i = 0; i < github->len; i++)
    {
      BzGithubApp *app = g_ptr_array_index (github, i);

      if (app->installed != NULL && *app->installed != '\0')
        g_hash_table_add (listed, app->installed);
    }

  g_hash_table_iter_init (&iter, foreign);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      const char *name            = key;
      const char *version         = value;
      g_autoptr (GPtrArray) files = NULL;
      gboolean added              = FALSE;

      if (g_hash_table_contains (listed, name) || g_hash_table_contains (sync, name))
        continue;
      files = installed_files (name, version);
      for (guint i = 0; files != NULL && i < files->len; i++)
        {
          const char *file                = g_ptr_array_index (files, i);
          g_autofree char *path           = NULL;
          g_autoptr (GFile) gfile         = NULL;
          g_autoptr (AsMetadata) metadata = NULL;
          AsComponent *cpt                = NULL;
          BzEntry     *entry              = NULL;

          if (!(g_str_has_prefix (file, "usr/share/metainfo/") || g_str_has_prefix (file, "usr/share/appdata/")) ||
              !(g_str_has_suffix (file, ".metainfo.xml") || g_str_has_suffix (file, ".appdata.xml")))
            continue;
          path     = g_strconcat ("/", file, NULL);
          gfile    = g_file_new_for_path (path);
          metadata = as_metadata_new ();
          if (!as_metadata_parse_file (metadata, gfile, AS_FORMAT_KIND_XML, NULL))
            continue;
          cpt = as_metadata_get_component (metadata);
          if (cpt == NULL || as_component_get_kind (cpt) != AS_COMPONENT_KIND_DESKTOP_APP ||
              as_component_get_id (cpt) == NULL)
            continue;
          entry = make_entry (BZ_PACMAN_AUR_REPO, name, NULL, version, cpt, NULL, NULL);
          if (entry == NULL)
            continue;
          bz_pacman_entry_set_local (BZ_PACMAN_ENTRY (entry), TRUE);
          g_object_set (entry, "reinstallable", FALSE, NULL);
          g_ptr_array_add (entries, entry);
          added = TRUE;
          break;
        }
      /* (no app description: by the app it puts in the menu) */
      if (!added)
        {
          g_autofree char *id      = NULL;
          g_autofree char *title   = NULL;
          g_autofree char *comment = NULL;
          BzEntry         *entry   = NULL;

          if (!shown_launcher (name, version, &id, &title, &comment))
            continue;
          entry = make_entry (BZ_PACMAN_AUR_REPO, name, NULL, version, NULL, comment, NULL);
          if (entry == NULL)
            continue;
          name_by_launcher (entry, id, title);
          bz_pacman_entry_set_local (BZ_PACMAN_ENTRY (entry), TRUE);
          g_object_set (entry, "reinstallable", FALSE, NULL);
          g_ptr_array_add (entries, entry);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Apps installed by hand: in the menu, no package manager's */

typedef struct
{
  char *id;   /* the .desktop file's name, without ".desktop" */
  char *path;
  char *appimage; /* the AppImage it starts, or NULL */
} DesktopApp;

static void
desktop_app_free (DesktopApp *app)
{
  /* (one handed on from the candidates leaves NULL there) */
  if (app == NULL)
    return;
  g_free (app->id);
  g_free (app->path);
  g_free (app->appimage);
  g_free (app);
}

/* Whether a menu entry is another installer's own (an AppImage's in
 * ~/Applications, a GitHub app's, a web app's, a game's of Steam, a
 * Distrobox's, a Flatpak's): those are listed by their own, or are not apps
 * of this system */
static gboolean
someone_elses (const char *file,
               GKeyFile   *keys)
{
  g_autofree char *exec = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_EXEC, NULL);
  g_autofree char *apps = bz_appimage_dir ();

  if (g_str_has_prefix (file, "flamingo-github-") || g_key_file_has_key (keys, G_KEY_FILE_DESKTOP_GROUP, "X-Flatpak", NULL))
    return TRUE;
  if (exec == NULL)
    return TRUE;
  return strstr (exec, apps) != NULL || strstr (exec, "steam://") != NULL || strstr (exec, "--app-id=") != NULL ||
         strstr (exec, "distrobox") != NULL || strstr (exec, "flatpak run") != NULL || strstr (exec, "snap run") != NULL;
}

/* The AppImage a menu entry starts (one kept elsewhere than ~/Applications,
 * which list_appimages has), or NULL */
static char *
launched_appimage (GKeyFile *keys)
{
  g_autofree char *exec = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_EXEC, NULL);
  g_auto (GStrv) argv   = NULL;

  if (exec == NULL || !g_shell_parse_argv (exec, NULL, &argv, NULL))
    return NULL;
  for (guint i = 0; argv[i] != NULL; i++)
    {
      g_autofree char *down = g_ascii_strdown (argv[i], -1);

      if (g_path_is_absolute (argv[i]) && g_str_has_suffix (down, ".appimage"))
        return g_strdup (argv[i]);
    }
  return NULL;
}

/* The menu's apps (shown, programs) that no package manager installed:
 * those in the user's and /usr/local's applications folders, and on pacman
 * systems the system folders' that no package owns (pacman -Qo: what
 * "make install" put there); a file that only stands in for a package's or a
 * Flatpak's (the same name in a system folder or Flatpak's exports) is that
 * one's. One hidden in the user's own folder (a menu editor's copy with
 * NoDisplay) is still installed: the system's own file says what it is, as
 * for a package's app hidden so. As DesktopApps */
static GPtrArray *
desktop_apps (GCancellable *cancellable)
{
  GPtrArray *out                   = g_ptr_array_new_with_free_func ((GDestroyNotify) desktop_app_free);
  g_autoptr (GHashTable) seen      = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GHashTable) packaged  = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GPtrArray) dirs       = g_ptr_array_new_with_free_func (g_free);
  g_autoptr (GPtrArray) candidates = g_ptr_array_new_with_free_func ((GDestroyNotify) desktop_app_free);
  g_autoptr (GPtrArray) to_ask     = g_ptr_array_new_with_free_func (g_free);
  const char *const *system        = g_get_system_data_dirs ();

  g_ptr_array_add (dirs, g_build_filename (g_get_user_data_dir (), "applications", NULL));
  for (guint i = 0; system[i] != NULL; i++)
    g_ptr_array_add (dirs, g_build_filename (system[i], "applications", NULL));

  for (guint d = 0; d < dirs->len; d++)
    {
      const char *dir           = g_ptr_array_index (dirs, d);
      g_autoptr (GDir) handle   = NULL;
      const char *file          = NULL;
      gboolean flatpaks         = strstr (dir, "/flatpak/exports/") != NULL || strstr (dir, "/snapd/") != NULL;
      gboolean user             = d == 0;
      gboolean local            = g_str_has_prefix (dir, "/usr/local/");

      if ((handle = g_dir_open (dir, 0, NULL)) == NULL)
        continue;
      while ((file = g_dir_read_name (handle)) != NULL)
        {
          g_autofree char *path   = NULL;
          g_autoptr (GKeyFile) keys = NULL;
          g_autofree char *type   = NULL;
          DesktopApp      *app    = NULL;

          if (!g_str_has_suffix (file, ".desktop"))
            continue;
          path = g_build_filename (dir, file, NULL);
          /* (a name seen in an earlier folder of the search order: whether
           * that one stands in for a package's is still to be asked) */
          if (g_hash_table_contains (seen, file))
            {
              if (!flatpaks && !user && !local && package_manager () == PM_PACMAN)
                g_ptr_array_add (to_ask, g_steal_pointer (&path));
              continue;
            }
          /* (what Flatpak or Snap put there, and the system folders'
           * where pacman cannot say who owns them, are someone's) */
          if (flatpaks || (!user && !local && package_manager () != PM_PACMAN))
            {
              g_hash_table_add (seen, g_strdup (file));
              g_hash_table_add (packaged, g_strdup (file));
              continue;
            }
          keys = g_key_file_new ();
          if (!g_key_file_load_from_file (keys, path, G_KEY_FILE_NONE, NULL) ||
              g_key_file_get_boolean (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NO_DISPLAY, NULL) ||
              g_key_file_get_boolean (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_HIDDEN, NULL))
            {
              /* (hidden by the user: the system's is looked at in its turn) */
              if (!user)
                g_hash_table_add (seen, g_strdup (file));
              continue;
            }
          g_hash_table_add (seen, g_strdup (file));
          type = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_TYPE, NULL);
          if (g_strcmp0 (type, G_KEY_FILE_DESKTOP_TYPE_APPLICATION) != 0 || someone_elses (file, keys))
            continue;
          app           = g_new0 (DesktopApp, 1);
          app->id       = g_strndup (file, strlen (file) - strlen (".desktop"));
          app->path     = g_steal_pointer (&path);
          app->appimage = launched_appimage (keys);
          if (!user && !local)
            g_ptr_array_add (to_ask, g_strdup (app->path));
          g_ptr_array_add (candidates, app);
        }
    }

  /* (the system folders' ones a package owns, asked all at once: pacman
   * says "is owned by" for each of those) */
  if (to_ask->len > 0)
    {
      g_autoptr (GStrvBuilder) argv     = g_strv_builder_new ();
      g_auto (GStrv) args               = NULL;
      g_autoptr (GSubprocess) sub       = NULL;
      g_autofree char *stdout_buf       = NULL;

      g_strv_builder_add_many (argv, "pacman", "-Qo", NULL);
      for (guint i = 0; i < to_ask->len; i++)
        g_strv_builder_add (argv, g_ptr_array_index (to_ask, i));
      args = g_strv_builder_end (argv);
      sub  = g_subprocess_newv ((const char *const *) args, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
      if (sub != NULL && g_subprocess_communicate_utf8 (sub, NULL, cancellable, &stdout_buf, NULL, NULL))
        {
          g_auto (GStrv) lines = g_strsplit (stdout_buf != NULL ? stdout_buf : "", "\n", -1);

          for (guint i = 0; lines[i] != NULL; i++)
            {
              const char *owned = strstr (lines[i], " is owned by ");

              if (owned != NULL)
                {
                  g_autofree char *owned_path = g_strndup (lines[i], owned - lines[i]);
                  g_autofree char *base       = g_path_get_basename (owned_path);

                  g_hash_table_add (packaged, g_steal_pointer (&base));
                }
            }
        }
      else
        /* (pacman did not answer: none of the system's is taken as by hand) */
        for (guint i = 0; i < to_ask->len; i++)
          g_hash_table_add (packaged, g_path_get_basename (g_ptr_array_index (to_ask, i)));
    }

  for (guint i = 0; i < candidates->len; i++)
    {
      DesktopApp      *app  = g_ptr_array_index (candidates, i);
      g_autofree char *file = g_strconcat (app->id, ".desktop", NULL);

      if (g_hash_table_contains (packaged, file))
        continue;
      /* (an AppImage with several menu entries is one app: the one with the
       * shortest name's) */
      if (app->appimage != NULL)
        {
          gboolean again = FALSE;

          if (!g_file_test (app->appimage, G_FILE_TEST_EXISTS))
            continue;
          /* (those before it were handed on, or left for a shorter one) */
          for (guint k = i + 1; k < candidates->len && !again; k++)
            {
              DesktopApp *other = g_ptr_array_index (candidates, k);

              again = g_strcmp0 (other->appimage, app->appimage) == 0 && strlen (other->id) < strlen (app->id);
            }
          for (guint k = 0; k < out->len && !again; k++)
            again = g_strcmp0 (((DesktopApp *) g_ptr_array_index (out, k))->appimage, app->appimage) == 0;
          if (again)
            continue;
        }
      /* (a stand-in for a package's or a Flatpak's under the same name; on
       * pacman systems the system folders' were asked about above) */
      {
        gboolean shadows = FALSE;

        for (guint d = 1; d < dirs->len && !shadows; d++)
          {
            g_autofree char *other = g_build_filename (g_ptr_array_index (dirs, d), file, NULL);

            if (package_manager () == PM_PACMAN && strstr (other, "/flatpak/exports/") == NULL && strstr (other, "/snapd/") == NULL)
              continue;
            shadows = g_strcmp0 (other, app->path) != 0 && g_file_test (other, G_FILE_TEST_EXISTS) &&
                      !g_str_has_prefix (other, "/usr/local/");
          }
        if (shadows)
          continue;
      }
      g_ptr_array_add (out, g_steal_pointer (&g_ptr_array_index (candidates, i)));
    }
  return out;
}

/* A themed icon's file (hicolor, or pixmaps), or @icon itself if a path */
static char *
themed_icon_file (const char *icon)
{
  static const char *sizes[]  = { "scalable", "512x512", "256x256", "192x192", "128x128", "96x96", "64x64", "48x48", NULL };
  g_autoptr (GPtrArray) bases = g_ptr_array_new_with_free_func (g_free);
  const char *const *system   = g_get_system_data_dirs ();

  if (icon == NULL || *icon == '\0')
    return NULL;
  if (g_path_is_absolute (icon))
    return g_file_test (icon, G_FILE_TEST_IS_REGULAR) ? g_strdup (icon) : NULL;
  g_ptr_array_add (bases, g_build_filename (g_get_user_data_dir (), "icons", NULL));
  g_ptr_array_add (bases, g_build_filename (g_get_home_dir (), ".icons", NULL));
  for (guint i = 0; system[i] != NULL; i++)
    g_ptr_array_add (bases, g_build_filename (system[i], "icons", NULL));
  for (guint b = 0; b < bases->len; b++)
    for (guint k = 0; sizes[k] != NULL; k++)
      for (guint e = 0; e < 2; e++)
        {
          g_autofree char *name = g_strconcat (icon, e == 0 ? ".svg" : ".png", NULL);
          g_autofree char *path = g_build_filename (g_ptr_array_index (bases, b), "hicolor", sizes[k], "apps", name, NULL);

          if (g_file_test (path, G_FILE_TEST_IS_REGULAR))
            return g_steal_pointer (&path);
        }
  for (guint i = 0; system[i] != NULL; i++)
    for (guint e = 0; e < 2; e++)
      {
        g_autofree char *name = g_strconcat (icon, e == 0 ? ".svg" : ".png", NULL);
        g_autofree char *path = g_build_filename (system[i], "pixmaps", name, NULL);

        if (g_file_test (path, G_FILE_TEST_IS_REGULAR))
          return g_steal_pointer (&path);
      }
  return NULL;
}

/* The apps installed by hand (desktop_apps), but those in @known, as
 * installed entries: named, described and drawn as their menu entries say */
static void
add_desktop_entries (GPtrArray *entries,
                     GPtrArray *apps,
                     GHashTable *known)
{
  for (guint i = 0; i < apps->len; i++)
    {
      DesktopApp      *app       = g_ptr_array_index (apps, i);
      g_autoptr (GKeyFile) keys  = g_key_file_new ();
      g_autofree char *title     = NULL;
      g_autofree char *comment   = NULL;
      g_autofree char *icon      = NULL;
      g_autofree char *icon_path = NULL;
      BzEntry         *entry     = NULL;

      if ((known != NULL && g_hash_table_contains (known, app->id)) ||
          !g_key_file_load_from_file (keys, app->path, G_KEY_FILE_NONE, NULL))
        continue;
      title   = g_key_file_get_locale_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NAME, NULL, NULL);
      comment = g_key_file_get_locale_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_COMMENT, NULL, NULL);
      icon    = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_ICON, NULL);
      entry   = make_entry (BZ_PACMAN_DESKTOP_REPO, app->id, app->id, NULL, NULL,
                            comment != NULL ? comment : _ ("An app installed by hand"), NULL);
      if (entry == NULL)
        continue;
      g_object_set (entry,
                    "title", title != NULL && *title != '\0' ? title : app->id,
                    "id", app->id,
                    "reinstallable", FALSE,
                    "searchable", FALSE,
                    NULL);
      bz_pacman_entry_set_gui (BZ_PACMAN_ENTRY (entry), TRUE);
      if ((icon_path = themed_icon_file (icon)) != NULL)
        {
          g_autofree char *module_dir      = bz_dup_module_dir ();
          g_autofree char *hash            = g_compute_checksum_for_string (G_CHECKSUM_MD5, icon_path, -1);
          g_autofree char *cache_name      = g_strdup_printf ("desktop-icon-%s%s", hash, g_str_has_suffix (icon_path, ".svg") ? ".svg" : ".png");
          g_autoptr (GFile) source         = g_file_new_for_path (icon_path);
          g_autoptr (GFile) cache_into     = g_file_new_build_filename (module_dir, bz_entry_get_unique_id_checksum (entry), cache_name, NULL);
          g_autoptr (BzAsyncTexture) image = bz_async_texture_new_lazy (source, cache_into);

          g_object_set (entry, "icon-paintable", image, NULL);
        }
      g_ptr_array_add (entries, entry);
    }
}

static DexFuture *spawn_task (BzPacmanInstance *self,
                              GCancellable     *cancellable,
                              DexFiberFunc      func);

/* What is installed by hand and was not when the store last looked: the
 * catalogue is made again once in a while, and a program "make install" put
 * there has to show at the next start, or at once. Known at first are the
 * ones in that catalogue (app_ids_filename). As appimages_rescan */
static DexFuture *
desktop_rescan_fiber (TaskData *data)
{
  BzPacmanInstance *self     = data->self;
  g_autoptr (GPtrArray) apps = desktop_apps (data->cancellable);
  g_autoptr (GHashTable) now = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GPtrArray) fresh = g_ptr_array_new_with_free_func (g_object_unref);
  GHashTableIter iter;
  gpointer       key = NULL;

  if (self->desktop_known == NULL)
    {
      g_autofree char *path   = app_ids_filename ();
      g_autofree char *text   = NULL;
      g_autofree char *prefix = bz_pacman_format_unique (BZ_PACMAN_DESKTOP_REPO, "");
      g_auto (GStrv) lines    = NULL;

      /* (no catalogue yet: it is being made, with all of them in it) */
      if (!g_file_get_contents (path, &text, NULL, NULL))
        goto done;
      self->desktop_known = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
      lines               = g_strsplit (text, "\n", -1);
      for (guint i = 0; lines[i] != NULL; i++)
        if (g_str_has_prefix (lines[i], prefix))
          g_hash_table_add (self->desktop_known, g_strdup (lines[i] + strlen (prefix)));
    }

  for (guint i = 0; i < apps->len; i++)
    g_hash_table_add (now, g_strdup (((DesktopApp *) g_ptr_array_index (apps, i))->id));
  add_desktop_entries (fresh, apps, self->desktop_known);

  g_hash_table_iter_init (&iter, self->desktop_known);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (!g_hash_table_contains (now, key))
      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();
        g_autofree char *unique_id              = bz_pacman_format_unique (BZ_PACMAN_DESKTOP_REPO, key);

        bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REMOVE_DONE);
        bz_backend_notification_set_unique_id (notif, unique_id);
        send_notif_all (self, notif);
      }
  if (fresh->len > 0)
    {
      AppImagesAdded *added = g_new0 (AppImagesAdded, 1);

      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

        bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_TELL_INCOMING);
        bz_backend_notification_set_n_incoming (notif, fresh->len);
        send_notif_all (self, notif);
      }
      added->self = g_object_ref (self);
      added->ids  = g_ptr_array_new_with_free_func (g_free);
      for (guint i = 0; i < fresh->len; i++)
        {
          g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

          bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REPLACE_ENTRY);
          bz_backend_notification_set_entry (notif, g_ptr_array_index (fresh, i));
          send_notif_all (self, notif);
          g_ptr_array_add (added->ids, g_strdup (bz_entry_get_unique_id (g_ptr_array_index (fresh, i))));
        }
      g_debug ("%u more apps installed by hand", fresh->len);
      g_timeout_add (1500, appimages_installed, added);
    }
  g_hash_table_unref (self->desktop_known);
  self->desktop_known = g_steal_pointer (&now);

done:
  g_atomic_int_set (&self->desktop_scanning, FALSE);
  return dex_future_new_true ();
}

static gboolean
desktop_rescan (gpointer user_data)
{
  BzPacmanInstance *self = user_data;

  /* (one is at it: again when it is done) */
  if (!g_atomic_int_compare_and_exchange (&self->desktop_scanning, FALSE, TRUE))
    return G_SOURCE_CONTINUE;
  self->desktop_scan = 0;
  dex_future_disown (spawn_task (self, NULL, (DexFiberFunc) desktop_rescan_fiber));
  return G_SOURCE_REMOVE;
}

/* (an installation writes for a while: looked at once it has settled) */
static void
desktop_rescan_soon (BzPacmanInstance *self)
{
  if (self->desktop_scan != 0)
    g_source_remove (self->desktop_scan);
  self->desktop_scan = g_timeout_add (2000, desktop_rescan, self);
}

static void
desktop_dir_changed (GFileMonitor     *monitor,
                     GFile            *file,
                     GFile            *other,
                     GFileMonitorEvent event,
                     BzPacmanInstance *self)
{
  desktop_rescan_soon (self);
}

static void
desktop_monitors_clear (BzPacmanInstance *self)
{
  for (guint i = 0; self->desktop_monitors != NULL && i < self->desktop_monitors->len; i++)
    {
      GFileMonitor *monitor = g_ptr_array_index (self->desktop_monitors, i);

      g_signal_handlers_disconnect_by_data (monitor, self);
      g_file_monitor_cancel (monitor);
    }
  g_clear_pointer (&self->desktop_monitors, g_ptr_array_unref);
}

/* From the store itself (bz_pacman_instance_watch_desktop_apps), once it
 * listens; not the worker that makes the catalogue */
void
bz_pacman_instance_watch_desktop_apps (BzPacmanInstance *self)
{
  const char *const *system  = g_get_system_data_dirs ();
  g_autoptr (GPtrArray) dirs = g_ptr_array_new_with_free_func (g_free);

  g_return_if_fail (BZ_IS_PACMAN_INSTANCE (self));
  if (self->desktop_monitors != NULL)
    return;
  self->desktop_monitors = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (dirs, g_build_filename (g_get_user_data_dir (), "applications", NULL));
  for (guint i = 0; system[i] != NULL; i++)
    g_ptr_array_add (dirs, g_build_filename (system[i], "applications", NULL));
  for (guint i = 0; i < dirs->len; i++)
    {
      g_autoptr (GFile) dir = g_file_new_for_path (g_ptr_array_index (dirs, i));
      GFileMonitor *monitor = g_file_monitor_directory (dir, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);

      if (monitor == NULL)
        continue;
      g_signal_connect (monitor, "changed", G_CALLBACK (desktop_dir_changed), self);
      g_ptr_array_add (self->desktop_monitors, monitor);
    }
  desktop_rescan_soon (self);
}

/* Whether pacman recorded @name @version as installed for itself (not as
 * another package's dependency): its local database's %REASON% */
static gboolean
explicitly_installed (const char *name,
                      const char *version)
{
  g_autofree char *path     = g_strdup_printf ("/var/lib/pacman/local/%s-%s/desc", name, version);
  g_autofree char *contents = NULL;
  const char      *reason   = NULL;

  if (!g_file_get_contents (path, &contents, NULL, NULL))
    return FALSE;
  reason = strstr (contents, "%REASON%\n");
  /* (no %REASON%: explicitly; 1: a dependency) */
  return reason == NULL || reason[strlen ("%REASON%\n")] != '1';
}

/* The app @name @version puts in the menu: the .desktop file of
 * usr/share/applications named after the package, else the first one shown
 * (DaVinci Resolve's, not its Control Panels Setup), its base name, name and
 * comment. FALSE: none shown */
static gboolean
shown_launcher (const char *name,
                const char *version,
                char      **out_id,
                char      **out_title,
                char      **out_comment)
{
  g_autoptr (GPtrArray) files = installed_files (name, version);
  g_autofree char *wanted     = squash (name);

  for (guint k = 0; files != NULL && files->len > 0 && k < 2 * files->len; k++)
    {
      guint            pass     = k / files->len;
      const char      *file     = g_ptr_array_index (files, k % files->len);
      g_autofree char *flat     = NULL;
      g_autofree char *path     = NULL;
      g_autofree char *base     = NULL;
      g_autofree char *type     = NULL;
      g_autoptr (GKeyFile) keys = g_key_file_new ();

      if (!g_str_has_prefix (file, "usr/share/applications/") || !g_str_has_suffix (file, ".desktop") ||
          strchr (file + strlen ("usr/share/applications/"), '/') != NULL)
        continue;
      base = g_path_get_basename (file);
      base[strlen (base) - strlen (".desktop")] = '\0';
      flat = squash (strrchr (base, '.') != NULL ? strrchr (base, '.') + 1 : base);
      if (pass == 0 && strstr (wanted, flat) == NULL && strstr (flat, wanted) == NULL)
        continue;
      path = g_strconcat ("/", file, NULL);
      if (!g_key_file_load_from_file (keys, path, G_KEY_FILE_NONE, NULL) ||
          g_key_file_get_boolean (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NO_DISPLAY, NULL) ||
          g_key_file_get_boolean (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_HIDDEN, NULL))
        continue;
      type = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_TYPE, NULL);
      if (g_strcmp0 (type, G_KEY_FILE_DESKTOP_TYPE_APPLICATION) != 0)
        continue;
      if (out_title != NULL)
        *out_title = g_key_file_get_locale_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NAME, NULL, NULL);
      if (out_comment != NULL)
        *out_comment = g_key_file_get_locale_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_COMMENT, NULL, NULL);
      if (out_id != NULL)
        *out_id = g_steal_pointer (&base);
      return TRUE;
    }
  return FALSE;
}

/* An entry of no app the catalogues know named by the app it puts in the
 * menu (shown_launcher): its ID and its name */
static void
name_by_launcher (BzEntry    *entry,
                  const char *id,
                  const char *title)
{
  g_object_set (entry, "id", id, NULL);
  if (title != NULL && *title != '\0')
    g_object_set (entry, "title", title, NULL);
  bz_pacman_entry_set_gui (BZ_PACMAN_ENTRY (entry), TRUE);
}

/* The installed packages of a repository no AppStream catalogue knows (a
 * vendor's own repository, as SignalRGB's in pacman.conf, 2026-12-24):
 * those installed for themselves that put an app in the menu (a .desktop
 * file in usr/share/applications that is shown), listed for the Library
 * by it, its name and comment, as their repository's, so updating and
 * removing them work as for any other */
static void
add_repo_app_entries (GPtrArray  *entries,
                      GHashTable *sync,
                      GHashTable *local)
{
  g_autoptr (GHashTable) listed = g_hash_table_new (g_str_hash, g_str_equal);
  GHashTableIter iter;
  gpointer       key   = NULL;
  gpointer       value = NULL;

  if (package_manager () != PM_PACMAN)
    return;
  for (guint i = 0; i < entries->len; i++)
    g_hash_table_add (listed, (gpointer) bz_pacman_entry_get_name (BZ_PACMAN_ENTRY (g_ptr_array_index (entries, i))));

  g_hash_table_iter_init (&iter, local);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      const char  *name            = key;
      const char  *version         = value;
      SyncPackage *pkg             = g_hash_table_lookup (sync, name);
      g_autofree char *id          = NULL;
      g_autofree char *title       = NULL;
      g_autofree char *comment     = NULL;
      BzEntry         *entry       = NULL;

      if (pkg == NULL || g_hash_table_contains (listed, name) || !explicitly_installed (name, version))
        continue;
      if (!shown_launcher (name, version, &id, &title, &comment))
        continue;
      entry = make_entry (pkg->repo, name, NULL, pkg->version, NULL, comment, NULL);
      if (entry == NULL)
        continue;
      name_by_launcher (entry, id, title);
      g_ptr_array_add (entries, entry);
    }
}

static DexFuture *
retrieve_entries_fiber (TaskData *data)
{
  gboolean launcher = FALSE;
  g_autofree char *lid = NULL;
  g_autofree char *ltitle = NULL;
  gboolean apps_only = TRUE;
  BzPacmanInstance *self              = data->self;
  GCancellable     *cancellable       = data->cancellable;
  g_autoptr (GError) local_error      = NULL;
  g_autoptr (GHashTable) sync         = NULL;
  g_autoptr (GHashTable) foreign      = NULL;
  g_autoptr (GHashTable) local        = NULL;
  g_autoptr (AsPool) pool             = NULL;
  g_autoptr (AsComponentBox) box      = NULL;
  g_autoptr (GHashTable) cpt_by_key   = NULL;
  g_autoptr (GHashTable) cpt_by_url   = NULL;   /* a project's address, when only one app has it */
  g_autoptr (GHashTable) url_shared   = NULL;
  g_autoptr (GHashTable) packaged     = NULL;
  g_autoptr (GHashTable) flatpak_ids  = NULL;   /* the Flatpak apps' IDs */
  g_autoptr (GHashTable) flatpak_by_name = NULL; /* their names, casefolded: the apps of each */
  g_autoptr (GPtrArray) entries       = NULL;
  g_autoptr (GMappedFile) meta        = NULL;

  sync = read_sync_packages (cancellable, &local_error);
  if (sync == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));
  foreign = read_local_packages (TRUE, cancellable, &local_error);
  if (foreign == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));
  local = read_local_packages (FALSE, cancellable, &local_error);
  if (local == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));

  pool = as_pool_new ();
  as_pool_set_flags (pool, AS_POOL_FLAG_LOAD_OS_CATALOG | AS_POOL_FLAG_LOAD_FLATPAK);
  if (!as_pool_load (pool, cancellable, &local_error))
    {
      g_warning ("No AppStream catalogue to match packages to: %s", local_error->message);
      g_clear_error (&local_error);
    }
  box = as_pool_get_components (pool);

  entries    = g_ptr_array_new_with_free_func (g_object_unref);
  cpt_by_key = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  cpt_by_url = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  url_shared = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  packaged   = g_hash_table_new (g_str_hash, g_str_equal);
  flatpak_ids     = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  flatpak_by_name = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_ptr_array_unref);

  for (guint i = 0; box != NULL && i < as_component_box_len (box); i++)
    {
      AsComponent     *cpt  = as_component_box_index (box, i);
      g_autofree char *nkey = NULL;
      GPtrArray       *same = NULL;

      if (as_component_get_kind (cpt) != AS_COMPONENT_KIND_DESKTOP_APP ||
          as_component_get_id (cpt) == NULL || !is_flatpak_component (cpt))
        continue;
      g_hash_table_add (flatpak_ids, plain_app_id (as_component_get_id (cpt)));
      if ((nkey = name_key (cpt)) == NULL)
        continue;
      same = g_hash_table_lookup (flatpak_by_name, nkey);
      if (same == NULL)
        {
          same = g_ptr_array_new_with_free_func (g_object_unref);
          g_hash_table_replace (flatpak_by_name, g_steal_pointer (&nkey), same);
        }
      g_ptr_array_add (same, g_object_ref (cpt));
    }

  for (guint i = 0; box != NULL && i < as_component_box_len (box); i++)
    {
      AsComponent *cpt           = as_component_box_index (box, i);
      gchar      **pkgnames      = NULL;
      g_autoptr (GPtrArray) keys = NULL;

      if (as_component_get_kind (cpt) != AS_COMPONENT_KIND_DESKTOP_APP ||
          as_component_get_id (cpt) == NULL)
        continue;

      /* the repositories' packages of the app */
      pkgnames = as_component_get_pkgnames (cpt);
      for (guint j = 0; pkgnames != NULL && pkgnames[j] != NULL; j++)
        {
          SyncPackage *pkg = g_hash_table_lookup (sync, pkgnames[j]);
          BzEntry     *entry = NULL;
          AsComponent *twin  = NULL;

          if (pkg == NULL || g_hash_table_contains (packaged, pkgnames[j]))
            continue;
          /* (named otherwise by the distribution: listed as the Flatpak's) */
          twin  = flatpak_twin (cpt, pkgnames[j], flatpak_ids, flatpak_by_name);
          entry = make_entry (pkg->repo, pkgnames[j], NULL, pkg->version, twin != NULL ? twin : cpt, NULL, NULL);
          if (entry != NULL)
            g_ptr_array_add (entries, entry);
          g_hash_table_add (packaged, pkgnames[j]);
        }

      /* the names an AUR package of it may have; the first app of a name,
       * or one with screenshots */
      keys = component_keys (cpt);
      for (guint j = 0; j < keys->len; j++)
        {
          const char  *key = g_ptr_array_index (keys, j);
          AsComponent *had = g_hash_table_lookup (cpt_by_key, key);

          g_autofree char *squashed = squash (key);
          g_autofree char *skey     = g_strconcat ("~", squashed, NULL);
          AsComponent *had_squashed = g_hash_table_lookup (cpt_by_key, skey);

          if (had == NULL ||
              (as_component_get_screenshots_all (had)->len == 0 &&
               as_component_get_screenshots_all (cpt)->len > 0))
            g_hash_table_replace (cpt_by_key, g_strdup (key), g_object_ref (cpt));
          /* (the same, written without its punctuation) */
          if (*squashed != '\0' &&
              (had_squashed == NULL ||
               (as_component_get_screenshots_all (had_squashed)->len == 0 &&
                as_component_get_screenshots_all (cpt)->len > 0)))
            g_hash_table_replace (cpt_by_key, g_steal_pointer (&skey), g_object_ref (cpt));
        }

      /* its project's addresses: homepage, sources, bug tracker */
      for (const AsUrlKind *kind = (const AsUrlKind[]) { AS_URL_KIND_HOMEPAGE, AS_URL_KIND_VCS_BROWSER,
                                                         AS_URL_KIND_BUGTRACKER, AS_URL_KIND_UNKNOWN };
           *kind != AS_URL_KIND_UNKNOWN; kind++)
        {
          g_autofree char *ukey = url_key (as_component_get_url (cpt, *kind));
          AsComponent     *had  = ukey != NULL ? g_hash_table_lookup (cpt_by_url, ukey) : NULL;

          if (ukey == NULL || g_hash_table_contains (url_shared, ukey))
            continue;
          if (had == NULL)
            g_hash_table_replace (cpt_by_url, g_strdup (ukey), g_object_ref (cpt));
          else if (g_strcmp0 (as_component_get_id (had), as_component_get_id (cpt)) != 0)
            {
              /* (two apps at one address, like a desktop's site: neither) */
              g_hash_table_remove (cpt_by_url, ukey);
              g_hash_table_add (url_shared, g_steal_pointer (&ukey));
            }
        }
    }

  /* the AUR's packages of the catalogues' apps, and the system's */
  meta      = aur_meta_load (cancellable);
  apps_only = aur_apps_only ();
  if (meta != NULL)
    {
      const char *contents = g_mapped_file_get_contents (meta);
      const char *end      = contents + g_mapped_file_get_length (meta);

      for (const char *line = contents; line < end;)
        {
          const char *nl            = memchr (line, '\n', end - line);
          gsize       len           = nl != NULL ? (gsize) (nl - line) : (gsize) (end - line);
          g_autofree char *copy     = g_strndup (line, len);
          g_auto (GStrv) fields     = g_strsplit (copy, "\t", META_LAST);
          g_autofree char *down     = NULL;
          g_autofree char *base     = NULL;
          AsComponent     *cpt      = NULL;
          BzEntry         *entry    = NULL;

          line += len + 1;
          if (g_strv_length (fields) < META_LAST ||
              g_hash_table_contains (sync, fields[META_NAME]))
            continue;

          down = g_ascii_strdown (fields[META_NAME], -1);
          base = base_name (fields[META_NAME]);
          cpt  = g_hash_table_lookup (cpt_by_key, down);
          if (cpt == NULL)
            cpt = g_hash_table_lookup (cpt_by_key, base);
          /* (written otherwise: unofficial-homestuck-collection) */
          for (const char *const *n = (const char *const[]) { down, base, NULL }; cpt == NULL && *n != NULL; n++)
            {
              g_autofree char *squashed = squash (*n);
              g_autofree char *skey     = g_strconcat ("~", squashed, NULL);

              if (*squashed != '\0')
                cpt = g_hash_table_lookup (cpt_by_key, skey);
            }
          /* (a build that provides the app's package: obs-studio-browser) */
          if (cpt == NULL && *fields[META_PROVIDES] != '\0')
            {
              g_auto (GStrv) provides = g_strsplit (fields[META_PROVIDES], ",", -1);

              for (guint k = 0; cpt == NULL && provides[k] != NULL; k++)
                {
                  g_autofree char *pdown = g_ascii_strdown (provides[k], -1);

                  cpt = g_hash_table_lookup (cpt_by_key, pdown);
                }
            }
          /* (found by its name alone: not when its project is another) */
          if (cpt != NULL && forge_conflict (cpt, fields[META_URL]))
            cpt = NULL;
          /* (the same project's address, when only one app has it) */
          if (cpt == NULL)
            {
              g_autofree char *ukey = url_key (fields[META_URL]);

              if (ukey != NULL)
                cpt = g_hash_table_lookup (cpt_by_url, ukey);
            }
          /* (an app only the distribution's catalogue names so: the Flatpak's) */
          if (cpt != NULL)
            {
              AsComponent *twin = flatpak_twin (cpt, base, flatpak_ids, flatpak_by_name);

              if (twin != NULL)
                cpt = twin;
            }
          if (cpt == NULL && !g_hash_table_contains (foreign, fields[META_NAME]))
            continue;
          /* (an installed package of no app the catalogues know: only an
           * app, as the AUR's list marks it or as the menu shows it: a -bin
           * that bundles its toolkit needs none, audacity4-bin, 2026-12-30) */
          launcher = FALSE;
          g_clear_pointer (&lid, g_free);
          g_clear_pointer (&ltitle, g_free);
          if (cpt == NULL && g_strcmp0 (fields[META_GUI], "1") != 0)
            {
              const char *have = g_hash_table_lookup (foreign, fields[META_NAME]);

              launcher = have != NULL && shown_launcher (fields[META_NAME], have, &lid, &ltitle, NULL);
              if (apps_only && !launcher)
                continue;
            }

          entry = make_entry (BZ_PACMAN_AUR_REPO, fields[META_NAME], fields[META_BASE],
                              fields[META_VERSION], cpt,
                              fields[META_DESCRIPTION], fields[META_URL]);
          if (entry != NULL)
            {
              if (cpt == NULL)
                bz_pacman_entry_set_gui (BZ_PACMAN_ENTRY (entry), g_strcmp0 (fields[META_GUI], "1") == 0);
              if (launcher)
                name_by_launcher (entry, lid, ltitle);
              g_ptr_array_add (entries, entry);
            }
        }
    }

  add_local_entries (entries, foreign, sync);
  add_repo_app_entries (entries, sync, local);
  {
    g_autoptr (GPtrArray) apps = desktop_apps (data->cancellable);

    add_desktop_entries (entries, apps, NULL);
  }
  add_appimage_entries (entries);
  add_github_entries (entries);
  add_snap_entries (entries, data->cancellable);
  g_debug ("%u entries of pacman's repositories, the AUR, ~/Applications and the menu", entries->len);

  /* (an installed one no catalogue gave an icon: the one it installed) */
  for (guint i = 0; i < entries->len; i++)
    {
      BzEntry    *entry   = g_ptr_array_index (entries, i);
      const char *name    = bz_pacman_entry_get_name (BZ_PACMAN_ENTRY (entry));
      const char *version = g_hash_table_lookup (local, name);

      if (version != NULL)
        set_installed_icon (entry, name, version);
    }

  {
    g_autoptr (GString) ids  = g_string_new (NULL);
    g_autofree char *path    = app_ids_filename ();
    g_autofree char *dir     = g_path_get_dirname (path);

    for (guint i = 0; i < entries->len; i++)
      g_string_append_printf (ids, "%s\n", bz_entry_get_unique_id (g_ptr_array_index (entries, i)));
    g_mkdir_with_parents (dir, 0755);
    if (!g_file_set_contents (path, ids->str, ids->len, &local_error))
      {
        g_warning ("%s", local_error->message);
        g_clear_error (&local_error);
      }
  }

  {
    g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

    bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_TELL_INCOMING);
    bz_backend_notification_set_n_incoming (notif, entries->len);
    send_notif_all (self, notif);
  }
  for (guint i = 0; i < entries->len; i++)
    {
      g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

      bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REPLACE_ENTRY);
      bz_backend_notification_set_entry (notif, g_ptr_array_index (entries, i));
      send_notif_all (self, notif);
    }

  return dex_future_new_true ();
}

/* The installed packages, by unique ID: those of a repository by it, the
 * others as the AUR's */
static DexFuture *
retrieve_install_ids_fiber (TaskData *data)
{
  g_autoptr (GError) local_error = NULL;
  g_autoptr (GHashTable) sync    = NULL;
  g_autoptr (GHashTable) local   = NULL;
  g_autoptr (GHashTable) ids     = NULL;
  GHashTableIter iter;
  gpointer       key   = NULL;
  gpointer       value = NULL;

  sync = read_sync_packages (data->cancellable, &local_error);
  if (sync == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));
  local = read_local_packages (FALSE, data->cancellable, &local_error);
  if (local == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));

  ids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  g_hash_table_iter_init (&iter, local);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      SyncPackage *pkg = g_hash_table_lookup (sync, key);

      g_hash_table_replace (ids,
                            bz_pacman_format_unique (pkg != NULL ? pkg->repo : BZ_PACMAN_AUR_REPO, key),
                            g_strdup (value));
    }
  /* (the AUR's, in the Arch container: AUR Support in a Container) */
  if (package_manager () != PM_PACMAN && bz_distrobox_aur_wanted ())
    {
      g_autoptr (GHashTable) boxed = bz_distrobox_foreign_packages (BZ_BOX_ARCH, data->cancellable);

      g_hash_table_iter_init (&iter, boxed);
      while (g_hash_table_iter_next (&iter, &key, &value))
        g_hash_table_replace (ids, bz_pacman_format_unique (BZ_PACMAN_AUR_REPO, key), g_strdup (value));
    }
  /* (the AppImages in ~/Applications) */
  {
    g_autoptr (GPtrArray) files = list_appimages ();

    for (guint i = 0; i < files->len; i++)
      g_hash_table_replace (ids, bz_pacman_format_unique (BZ_PACMAN_APPIMAGE_REPO, g_ptr_array_index (files, i)),
                            g_strdup (""));
  }
  /* (the apps installed by hand) */
  {
    g_autoptr (GPtrArray) apps = desktop_apps (data->cancellable);

    for (guint i = 0; i < apps->len; i++)
      g_hash_table_replace (ids, bz_pacman_format_unique (BZ_PACMAN_DESKTOP_REPO, ((DesktopApp *) g_ptr_array_index (apps, i))->id),
                            g_strdup (""));
  }
  /* (the apps from GitHub repositories) */
  {
    g_autoptr (GPtrArray) apps = bz_github_apps_load ();

    for (guint i = 0; i < apps->len; i++)
      {
        BzGithubApp     *app  = g_ptr_array_index (apps, i);
        g_autofree char *gkey = bz_github_app_key (app);

        g_hash_table_replace (ids, bz_pacman_format_unique (BZ_PACMAN_GITHUB_REPO, gkey),
                              g_strdup (app->tag != NULL ? app->tag : ""));
      }
  }

  /* (the snaps, Snap Support on) */
  if (bz_snap_wanted ())
    {
      g_autoptr (GPtrArray) snaps = bz_snap_list_installed (data->cancellable, NULL);

      for (guint i = 0; snaps != NULL && i < snaps->len; i++)
        {
          const BzSnap *snap = g_ptr_array_index (snaps, i);

          g_hash_table_replace (ids, bz_pacman_format_unique (BZ_PACMAN_SNAP_REPO, snap->name),
                                g_strdup (snap->version != NULL ? snap->version : ""));
        }
    }

  return dex_future_new_take_boxed (G_TYPE_HASH_TABLE, g_steal_pointer (&ids));
}

/* The AppImages in ~/Applications with a newer build out, as update IDs;
 * each looked for at most once an hour, what was found kept for the update */
static void
add_appimage_updates (BzPacmanInstance *self,
                      GPtrArray        *ids,
                      GCancellable     *cancellable)
{
  g_autoptr (GPtrArray) files    = list_appimages ();
  g_autofree char *apps          = bz_appimage_dir ();
  g_autoptr (SoupSession) session = NULL;
  gint64 now                     = g_get_real_time ();

  for (guint i = 0; i < files->len; i++)
    {
      const char      *file                 = g_ptr_array_index (files, i);
      g_autofree char *path                 = g_build_filename (apps, file, NULL);
      g_autoptr (BzAppImageUpdate) update   = NULL;
      g_autoptr (GError) local_error        = NULL;
      gint64          *when                 = NULL;
      gboolean         known                = FALSE;

      g_mutex_lock (&self->appimage_mutex);
      when  = g_hash_table_lookup (self->appimage_checked, file);
      known = when != NULL && now - *when < APPIMAGE_CHECK_EVERY;
      if (known && g_hash_table_contains (self->appimage_updates, file))
        g_ptr_array_add (ids, bz_pacman_format_unique (BZ_PACMAN_APPIMAGE_REPO, file));
      g_mutex_unlock (&self->appimage_mutex);
      if (known)
        continue;

      if (session == NULL)
        {
          session = soup_session_new ();
          soup_session_set_user_agent (session, "Flamingo-Store");
        }
      if (!bz_appimage_check (session, path, &update, cancellable, &local_error))
        g_debug ("AppImage %s: no update known: %s", file, local_error->message);

      g_mutex_lock (&self->appimage_mutex);
      g_hash_table_replace (self->appimage_checked, g_strdup (file), g_memdup2 (&now, sizeof now));
      if (update != NULL)
        {
          g_debug ("AppImage %s: %s is out", file, update->filename != NULL ? update->filename : update->url);
          g_hash_table_replace (self->appimage_updates, g_strdup (file), g_steal_pointer (&update));
          g_ptr_array_add (ids, bz_pacman_format_unique (BZ_PACMAN_APPIMAGE_REPO, file));
        }
      else
        g_hash_table_remove (self->appimage_updates, file);
      g_mutex_unlock (&self->appimage_mutex);
    }
}

/* The apps from GitHub repositories with a newer release (with a file of
 * their kind and name), as update IDs; each repository asked at most once
 * an hour, the release kept for the update */
static void
add_github_updates (BzPacmanInstance *self,
                    GPtrArray        *ids,
                    GCancellable     *cancellable)
{
  g_autoptr (GPtrArray) apps      = bz_github_apps_load ();
  g_autoptr (SoupSession) session = NULL;
  gint64 now                      = g_get_real_time ();

  for (guint i = 0; i < apps->len; i++)
    {
      BzGithubApp     *app              = g_ptr_array_index (apps, i);
      g_autofree char *key              = bz_github_app_key (app);
      g_autoptr (BzGithubRelease) newer = NULL;
      g_autoptr (GError) local_error    = NULL;
      gint64          *when             = NULL;
      gboolean         known            = FALSE;

      /* (installed from a file here: there is nowhere to update it from) */
      if (bz_github_app_is_local (app))
        continue;

      g_mutex_lock (&self->appimage_mutex);
      when  = g_hash_table_lookup (self->github_checked, key);
      known = when != NULL && now - *when < APPIMAGE_CHECK_EVERY;
      if (known && g_hash_table_contains (self->github_updates, key))
        g_ptr_array_add (ids, bz_pacman_format_unique (BZ_PACMAN_GITHUB_REPO, key));
      g_mutex_unlock (&self->appimage_mutex);
      if (known)
        continue;

      if (session == NULL)
        {
          session = soup_session_new ();
          soup_session_set_user_agent (session, "Flamingo-Store");
        }
      newer = bz_github_fetch (session, app->owner, app->repo, app->prerelease,
                               bz_pacman_instance_native_format (), cancellable, &local_error);
      if (newer == NULL)
        g_debug ("%s: no release known: %s", key, local_error->message);
      /* (newer: another tag, with a file for this one) */
      if (newer != NULL && (g_strcmp0 (newer->tag, app->tag) == 0 || bz_github_release_match (newer, app) == NULL))
        g_clear_pointer (&newer, bz_github_release_free);

      g_mutex_lock (&self->appimage_mutex);
      g_hash_table_replace (self->github_checked, g_strdup (key), g_memdup2 (&now, sizeof now));
      if (newer != NULL)
        {
          g_hash_table_replace (self->github_updates, g_strdup (key), g_steal_pointer (&newer));
          g_ptr_array_add (ids, bz_pacman_format_unique (BZ_PACMAN_GITHUB_REPO, key));
        }
      else
        g_hash_table_remove (self->github_updates, key);
      g_mutex_unlock (&self->appimage_mutex);
    }
}

/* The packages with an update: a repository's newer version (from the lists
 * pacman last synchronised), the AUR's newer version; and the AppImages' */
static void add_flamingo_update (GPtrArray *ids, GCancellable *cancellable);

static DexFuture *
retrieve_update_ids_fiber (TaskData *data)
{
  g_autoptr (GError) local_error = NULL;
  g_autoptr (GHashTable) sync    = NULL;
  g_autoptr (GHashTable) foreign = NULL;
  g_autoptr (GMappedFile) meta   = NULL;
  g_autoptr (GPtrArray) ids      = NULL;
  g_autoptr (GHashTable) apps    = NULL;
  GHashTableIter iter;
  gpointer       key   = NULL;
  gpointer       value = NULL;

  g_free (fresh_db (TRUE, data->cancellable));
  sync = read_sync_packages (data->cancellable, &local_error);
  if (sync == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));
  foreign = read_local_packages (TRUE, data->cancellable, &local_error);
  if (foreign == NULL)
    return dex_future_new_for_error (g_steal_pointer (&local_error));

  {
    g_autofree char *path     = app_ids_filename ();
    g_autofree char *contents = NULL;
    g_auto (GStrv) lines      = NULL;

    apps = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    if (g_file_get_contents (path, &contents, NULL, NULL))
      {
        lines = g_strsplit (contents, "\n", -1);
        for (guint i = 0; lines[i] != NULL; i++)
          if (*lines[i] != '\0')
            g_hash_table_add (apps, g_strdup (lines[i]));
      }
  }

  ids = g_ptr_array_new_with_free_func (g_free);
  g_hash_table_iter_init (&iter, sync);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      SyncPackage *pkg = value;

      g_autofree char *unique_id = NULL;

      if (!pkg->upgradable || pkg->installed_version == NULL)
        continue;
      unique_id = bz_pacman_format_unique (pkg->repo, key);
      if (g_hash_table_contains (apps, unique_id))
        g_ptr_array_add (ids, g_steal_pointer (&unique_id));
      else
        /* a package that is no app: in "Other Updates", by an ID that says
         * all it needs (it has no entry in the cache) */
        g_ptr_array_add (ids, g_strdup_printf (BZ_PACMAN_OTHER_UPDATE_PREFIX "%s::%s::%s::%s",
                                               pkg->repo, (const char *) key,
                                               pkg->installed_version, pkg->version));
    }

  if (g_hash_table_size (foreign) > 0)
    {
      g_autofree char *filename = aur_meta_filename ();

      meta = g_mapped_file_new (filename, FALSE, NULL);
    }
  if (meta != NULL)
    {
      const char *contents = g_mapped_file_get_contents (meta);
      const char *end      = contents + g_mapped_file_get_length (meta);

      for (const char *line = contents; line < end;)
        {
          const char *nl        = memchr (line, '\n', end - line);
          gsize       len       = nl != NULL ? (gsize) (nl - line) : (gsize) (end - line);
          const char *tab       = memchr (line, '\t', len);
          g_autofree char *name = NULL;
          const char *installed = NULL;

          if (tab != NULL)
            {
              name      = g_strndup (line, tab - line);
              installed = g_hash_table_lookup (foreign, name);
            }
          if (installed != NULL)
            {
              g_autofree char *copy = g_strndup (line, len);
              g_auto (GStrv) fields = g_strsplit (copy, "\t", META_LAST);

              g_autofree char *unique_id = bz_pacman_format_unique (BZ_PACMAN_AUR_REPO, name);

              if (g_strv_length (fields) < META_LAST || vercmp (fields[META_VERSION], installed) <= 0)
                ;
              else if (g_hash_table_contains (apps, unique_id))
                g_ptr_array_add (ids, g_steal_pointer (&unique_id));
              else
                /* (one of no app: in "Other Updates", built from the
                 * AUR once its build files were read) */
                g_ptr_array_add (ids, g_strdup_printf (BZ_PACMAN_OTHER_UPDATE_PREFIX "%s::%s::%s::%s::%s",
                                                       BZ_PACMAN_AUR_REPO, name, installed,
                                                       fields[META_VERSION], fields[META_BASE]));
            }
          line += len + 1;
        }
    }

  add_appimage_updates (data->self, ids, data->cancellable);
  add_github_updates (data->self, ids, data->cancellable);
  add_flamingo_update (ids, data->cancellable);
  /* (the snaps snapd has a newer revision of, Snap Support on; snapd
   * updates them by itself too) */
  if (bz_snap_wanted ())
    {
      g_autoptr (GHashTable) refresh = bz_snap_list_refreshable (data->cancellable, NULL);
      GHashTableIter         snaps;
      gpointer               name = NULL;

      g_hash_table_iter_init (&snaps, refresh);
      while (g_hash_table_iter_next (&snaps, &name, NULL))
        {
          g_autofree char *unique_id = bz_pacman_format_unique (BZ_PACMAN_SNAP_REPO, name);

          if (g_hash_table_contains (apps, unique_id))
            g_ptr_array_add (ids, g_steal_pointer (&unique_id));
        }
    }

  return dex_future_new_take_boxed (G_TYPE_PTR_ARRAY, g_steal_pointer (&ids));
}

/* The Snap Store, as a repository: what "Via" names under Install */
static void
add_snap_repository (GListStore *repos)
{
  g_autoptr (BzRepository) store = NULL;

  if (!bz_snap_wanted ())
    return;
  store = g_object_new (BZ_TYPE_REPOSITORY,
                        "name", BZ_PACMAN_SNAP_REPO,
                        "title", _ ("Snap Store"),
                        "url", "https://snapcraft.io",
                        "is-user", FALSE,
                        NULL);
  g_list_store_append (repos, store);
}

static DexFuture *
list_repositories_fiber (TaskData *data)
{
  const char *argv[]             = { "pacman-conf", "--repo-list", NULL };
  g_autofree char *output        = NULL;
  g_auto (GStrv) names           = NULL;
  g_autoptr (GError) local_error = NULL;
  g_autoptr (GListStore) repos   = NULL;

  repos = g_list_store_new (BZ_TYPE_REPOSITORY);

  /* (the others': the repositories their packages are of) */
  if (package_manager () != PM_PACMAN)
    {
      g_autoptr (GHashTable) sync = read_sync_packages (data->cancellable, &local_error);
      g_autoptr (GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
      g_autoptr (GPtrArray) sorted = g_ptr_array_new ();
      GHashTableIter iter;
      gpointer       value = NULL;

      if (sync == NULL)
        return dex_future_new_for_error (g_steal_pointer (&local_error));
      g_hash_table_iter_init (&iter, sync);
      while (g_hash_table_iter_next (&iter, NULL, &value))
        if (g_hash_table_add (seen, ((SyncPackage *) value)->repo))
          g_ptr_array_add (sorted, ((SyncPackage *) value)->repo);
      g_ptr_array_sort_values (sorted, (GCompareFunc) g_strcmp0);
      for (guint i = 0; i < sorted->len; i++)
        {
          const char *name              = g_ptr_array_index (sorted, i);
          g_autoptr (BzRepository) repo = NULL;
          g_autofree char *title        = NULL;

          switch (package_manager ())
            {
            case PM_APT:
              /* Translators: a repository of APT's (Debian, Ubuntu), e.g. "APT (noble-updates)" */
              title = g_strdup_printf (_ ("APT (%s)"), name);
              break;
            case PM_DNF:
              /* Translators: a repository of DNF's (Fedora), e.g. "DNF (fedora)" */
              title = g_strdup_printf (_ ("DNF (%s)"), name);
              break;
            default:
              /* Translators: a repository of Zypper's (openSUSE), e.g. "Zypper (Main Repository (OSS))" */
              title = g_strdup_printf (_ ("Zypper (%s)"), name);
              break;
            }
          repo = g_object_new (BZ_TYPE_REPOSITORY,
                               "name", name,
                               "title", title,
                               "is-user", FALSE,
                               NULL);
          g_list_store_append (repos, repo);
        }
      add_snap_repository (repos);
      return dex_future_new_take_object (g_steal_pointer (&repos));
    }

  if (!run_command (argv, &output, data->cancellable, &local_error))
    return dex_future_new_for_error (g_steal_pointer (&local_error));

  names = g_strsplit (output, "\n", -1);
  for (guint i = 0; names[i] != NULL; i++)
    {
      g_autoptr (BzRepository) repo = NULL;
      g_autofree char *title        = NULL;

      if (*names[i] == '\0')
        continue;
      /* Translators: a repository of pacman's, e.g. "Pacman (extra)" */
      title = g_strdup_printf (_ ("Pacman (%s)"), names[i]);
      repo  = g_object_new (BZ_TYPE_REPOSITORY,
                            "name", names[i],
                            "title", title,
                            "is-user", FALSE,
                            NULL);
      g_list_store_append (repos, repo);
    }

  {
    g_autoptr (BzRepository) aur = g_object_new (BZ_TYPE_REPOSITORY,
                                                 "name", BZ_PACMAN_AUR_REPO,
                                                 "title", _ ("AUR"),
                                                 "url", "https://aur.archlinux.org",
                                                 "is-user", FALSE,
                                                 NULL);
    g_list_store_append (repos, aur);
  }
  add_snap_repository (repos);

  return dex_future_new_take_object (g_steal_pointer (&repos));
}

/* ------------------------------------------------------------------ */
/* transactions */

static void
send_op (TransactionData                *data,
         BzBackendTransactionOpPayload  *op,
         double                          progress,
         const char                     *status)
{
  g_autoptr (BzBackendTransactionOpProgressPayload) payload = NULL;

  if (data->channel == NULL)
    return;
  if (status == NULL)
    {
      dex_await (dex_channel_send (data->channel, dex_future_new_for_object (op)), NULL);
      return;
    }

  payload = bz_backend_transaction_op_progress_payload_new ();
  bz_backend_transaction_op_progress_payload_set_op (payload, op);
  bz_backend_transaction_op_progress_payload_set_status (payload, status);
  bz_backend_transaction_op_progress_payload_set_is_estimating (payload, progress <= 0.0);
  bz_backend_transaction_op_progress_payload_set_progress (payload, progress);
  bz_backend_transaction_op_progress_payload_set_total_progress (payload, progress);
  bz_backend_transaction_op_progress_payload_set_start_time (payload, g_get_monotonic_time ());
  dex_await (dex_channel_send (data->channel, dex_future_new_for_object (payload)), NULL);
}

/* How far an operation has got, told to the install buttons as their
 * outline (as Flatpak's): pacman's and makepkg's own steps, read from what
 * they print, each a share of [base, base + span] of the whole */
typedef struct
{
  TransactionData *data;
  GPtrArray       *ops;    /* (element-type BzBackendTransactionOpPayload) */
  const char      *status;
  double           base;
  double           span;
  double           last;
  /* pacman: the packages it does, and how many it has fetched and done */
  guint            total;
  guint            fetched;
  guint            done;
} Progress;

static void
progress_tell (Progress *pr,
               double    fraction)
{
  double at = pr->base + pr->span * CLAMP (fraction, 0.0, 1.0);

  /* (never back, never done before it is: done is the op's last word;
   * above 0, or it reads as "estimating") */
  at = CLAMP (at, 0.01, 0.99);
  if (at <= pr->last + 0.004)
    return;
  pr->last = at;
  for (guint i = 0; i < pr->ops->len; i++)
    send_op (pr->data, g_ptr_array_index (pr->ops, i), at, pr->status);
}

/* pacman's lines without a terminal (no bars): "Packages (3) …", " foo
 * downloading...", "checking package integrity...", "installing foo...",
 * ":: Running post-transaction hooks..." */
static void
pacman_line (const char *line,
             gpointer    user_data)
{
  Progress   *pr = user_data;
  const char *l  = line;
  double      n;

  while (*l == ' ')
    l++;
  if (g_str_has_prefix (l, "Packages (") || g_str_has_prefix (l, "Package ("))
    {
      pr->total = (guint) g_ascii_strtoull (strchr (l, '(') + 1, NULL, 10);
      progress_tell (pr, 0.03);
      return;
    }
  n = MAX (pr->total, 1);
  if (g_str_has_suffix (l, " downloading...") || g_str_has_prefix (l, "downloading "))
    progress_tell (pr, 0.05 + 0.4 * MIN (++pr->fetched, n) / n);
  else if (g_str_has_prefix (l, "checking keyring"))
    progress_tell (pr, 0.47);
  else if (g_str_has_prefix (l, "checking package integrity"))
    progress_tell (pr, 0.5);
  else if (g_str_has_prefix (l, "loading package files"))
    progress_tell (pr, 0.54);
  else if (g_str_has_prefix (l, "checking for file conflicts"))
    progress_tell (pr, 0.57);
  else if (g_str_has_prefix (l, "checking available disk space"))
    progress_tell (pr, 0.6);
  else if (g_str_has_prefix (l, "installing ") || g_str_has_prefix (l, "upgrading ") ||
           g_str_has_prefix (l, "reinstalling ") || g_str_has_prefix (l, "downgrading ") ||
           g_str_has_prefix (l, "removing "))
    progress_tell (pr, 0.62 + 0.3 * MIN (++pr->done, n) / n);
  else if (strstr (l, "Running post-transaction hooks") != NULL)
    progress_tell (pr, 0.94);
}

/* APT's status lines (-o APT::Status-Fd=1): "dlstatus:N:PERCENT:…" while
 * it fetches, "pmstatus:PACKAGE:PERCENT:…" while dpkg works */
static void
apt_line (const char *line,
          gpointer    user_data)
{
  Progress *pr = user_data;
  g_auto (GStrv) f = g_strsplit (line, ":", 4);

  if (g_strv_length (f) < 3)
    return;
  if (g_strcmp0 (f[0], "dlstatus") == 0)
    progress_tell (pr, 0.03 + 0.42 * g_ascii_strtod (f[2], NULL) / 100.0);
  else if (g_strcmp0 (f[0], "pmstatus") == 0)
    progress_tell (pr, 0.5 + 0.45 * g_ascii_strtod (f[2], NULL) / 100.0);
}

/* "[N/M]" or "(N/M)" in a line: N / M, or -1 */
static double
step_of (const char *line,
         char        open)
{
  const char *at = strchr (line, open);
  char       *end = NULL;
  guint64     n   = 0;
  guint64     m   = 0;

  if (at == NULL)
    return -1;
  n = g_ascii_strtoull (at + 1, &end, 10);
  if (end == NULL || *end != '/')
    return -1;
  m = g_ascii_strtoull (end + 1, NULL, 10);
  return m > 0 ? (double) MIN (n, m) / m : -1;
}

/* DNF's: "[N/M] name… 100% |" as it fetches, then, after "Running
 * transaction", "[N/M] Installing name…" */
static void
dnf_line (const char *line,
          gpointer    user_data)
{
  Progress *pr = user_data;
  double    s  = 0;

  if (strstr (line, "Running transaction") != NULL || strstr (line, "Transaction check") != NULL)
    {
      pr->done = 1;
      progress_tell (pr, 0.5);
      return;
    }
  if ((s = step_of (line, '[')) < 0)
    return;
  progress_tell (pr, pr->done ? 0.55 + 0.4 * s : 0.05 + 0.4 * s);
}

/* Zypper's: "Retrieving: name…" as it fetches, "(N/M) Installing: name…"
 * (Removing…) as it works */
static void
zypper_line (const char *line,
             gpointer    user_data)
{
  Progress *pr = user_data;
  double    s  = step_of (line, '(');

  if (strstr (line, "Retrieving") != NULL && s >= 0)
    progress_tell (pr, 0.05 + 0.4 * s);
  else if ((strstr (line, "Installing") != NULL || strstr (line, "Removing") != NULL) && s >= 0)
    progress_tell (pr, 0.5 + 0.45 * s);
}

/* makepkg's steps ("==> Starting build()…"): building is most of it */
static void
makepkg_line (const char *line,
              gpointer    user_data)
{
  static const struct { const char *step; double at; } steps[] = {
    { "==> Making package", 0.02 },
    { "==> Retrieving sources", 0.05 },
    { "==> Validating source", 0.12 },
    { "==> Extracting sources", 0.16 },
    { "==> Starting prepare()", 0.2 },
    { "==> Starting pkgver()", 0.22 },
    { "==> Starting build()", 0.25 },
    { "==> Starting check()", 0.72 },
    { "==> Entering fakeroot", 0.78 },
    { "==> Starting package()", 0.8 },
    { "==> Tidying install", 0.88 },
    { "==> Creating package", 0.92 },
    { "==> Finished making", 1.0 },
  };

  for (guint i = 0; i < G_N_ELEMENTS (steps); i++)
    if (g_str_has_prefix (line, steps[i].step))
      {
        progress_tell (user_data, steps[i].at);
        return;
      }
}

/* pacman run for @ops' progress over [base, base + span] */
static gboolean
run_pacman (TransactionData    *data,
            const char *const  *argv,
            GPtrArray          *ops,
            const char         *status,
            double              base,
            double              span,
            GError            **error)
{
  Progress pr = { data, ops, status, base, span, 0.0, 0, 0, 0 };
  void (*on_line) (const char *, gpointer) = pacman_line;

  switch (package_manager ())
    {
    case PM_APT:
      on_line = apt_line;
      break;
    case PM_DNF:
      on_line = dnf_line;
      break;
    case PM_ZYPPER:
      on_line = zypper_line;
      break;
    default:
      break;
    }
  return run_command_lines (argv, NULL, NULL, NULL, on_line, &pr, data->cancellable, error);
}

/* pacman for the AUR's packages: the system's, or on another system the
 * Arch container's (AUR Support in a Container: pkexec there is its sudo) */
static gboolean
run_aur_pacman (TransactionData    *data,
                const char *const  *argv,
                GPtrArray          *ops,
                const char         *status,
                double              base,
                double              span,
                GError            **error)
{
  Progress pr                = { data, ops, status, base, span, 0.0, 0, 0, 0 };
  g_autoptr (GPtrArray) boxed = NULL;

  if (package_manager () == PM_PACMAN)
    return run_pacman (data, argv, ops, status, base, span, error);
  boxed = bz_distrobox_argv (BZ_BOX_ARCH, argv);
  return run_command_lines ((const char *const *) boxed->pdata, NULL, NULL, NULL, pacman_line, &pr, data->cancellable, error);
}

/* Runs pacman (@command, after pkexec: the package manager and its
 * arguments) through pkexec for @entries: one operation each, one command
 * for all, as pacman does them together */
static void
run_operation (TransactionData           *data,
               GPtrArray                 *entries,
               const char *const         *command,
               BzBackendNotificationKind  done_kind,
               const char                *status,
               GHashTable                *errored)
{
  g_autoptr (GPtrArray) argv     = NULL;
  g_autoptr (GPtrArray) ops      = NULL;
  g_autoptr (GError) local_error = NULL;
  g_autoptr (GHashTable) local   = NULL;
  gboolean ok                    = FALSE;

  if (entries == NULL || entries->len == 0)
    return;

  argv = g_ptr_array_new ();
  ops  = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (argv, (gpointer) "pkexec");
  for (guint i = 0; command[i] != NULL; i++)
    g_ptr_array_add (argv, (gpointer) command[i]);

  for (guint i = 0; i < entries->len; i++)
    {
      BzPacmanEntry *entry                          = g_ptr_array_index (entries, i);
      g_autoptr (BzBackendTransactionOpPayload) op = bz_backend_transaction_op_payload_new ();

      bz_backend_transaction_op_payload_set_entry (op, BZ_ENTRY (entry));
      bz_backend_transaction_op_payload_set_name (op, bz_pacman_entry_get_name (entry));
      send_op (data, op, 0.0, NULL);
      send_op (data, op, 0.0, status);
      g_ptr_array_add (ops, g_object_ref (op));
      g_ptr_array_add (argv, (gpointer) bz_pacman_entry_get_name (entry));
    }
  g_ptr_array_add (argv, NULL);

  ok    = run_pacman (data, (const char *const *) argv->pdata, ops, status, 0.0, 1.0, &local_error);
  local = read_local_packages (FALSE, NULL, NULL);

  for (guint i = 0; i < entries->len; i++)
    {
      BzPacmanEntry                 *entry = g_ptr_array_index (entries, i);
      BzBackendTransactionOpPayload *op    = g_ptr_array_index (ops, i);

      if (!ok)
        {
          g_object_set_data_full (G_OBJECT (op), "error", g_strdup (local_error->message), g_free);
          g_hash_table_replace (errored, g_object_ref (entry), g_error_copy (local_error));
          send_op (data, op, 1.0, NULL);
          continue;
        }

      send_op (data, op, 1.0, NULL);
      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();
        const char *version = local != NULL ? g_hash_table_lookup (local, bz_pacman_entry_get_name (entry)) : NULL;

        bz_backend_notification_set_kind (notif, done_kind);
        bz_backend_notification_set_unique_id (notif, bz_entry_get_unique_id (BZ_ENTRY (entry)));
        if (version != NULL)
          bz_backend_notification_set_version (notif, version);
        send_notif_all (data->self, notif);
      }
    }
}

/* Splits @entries into the repositories' and the AUR's (in @out_aur when
 * given; refused otherwise) */
static GPtrArray *
repository_entries (GPtrArray   *entries,
                    GPtrArray   *out_aur,
                    GHashTable  *errored)
{
  GPtrArray *repo_entries = g_ptr_array_new_with_free_func (g_object_unref);

  for (guint i = 0; entries != NULL && i < entries->len; i++)
    {
      BzPacmanEntry *entry = g_ptr_array_index (entries, i);

      if (bz_pacman_entry_is_appimage (entry))
        g_hash_table_replace (
            errored, g_object_ref (entry),
            g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                         _ ("%s is an AppImage: open it in Files to install it"),
                         bz_pacman_entry_get_name (entry)));
      else if (bz_pacman_entry_is_desktop (entry))
        g_hash_table_replace (
            errored, g_object_ref (entry),
            g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                         _ ("%s was installed by hand: update or remove it the way it was installed"),
                         bz_pacman_entry_get_name (entry)));
      else if (!bz_pacman_entry_is_aur (entry))
        g_ptr_array_add (repo_entries, g_object_ref (entry));
      else if (out_aur != NULL)
        g_ptr_array_add (out_aur, g_object_ref (entry));
      else
        g_hash_table_replace (
            errored, g_object_ref (entry),
            g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                         _ ("Updating %s from the AUR needs its new build files reviewed, "
                            "which Flamingo Store cannot do from here yet"),
                         bz_pacman_entry_get_name (entry)));
    }
  return repo_entries;
}

/* ------------------------------------------------------------------ */
/* building from the AUR */

/* Runs makepkg in @dir, its output in @log; stops it when cancelled; its
 * steps told through @pr (nullable) */
static gboolean
run_makepkg (const char   *dir,
             const char   *log,
             Progress     *pr,
             GCancellable *cancellable,
             GError      **error)
{
  /* no -s: the dependencies were installed before, with the user's
   * consent; makepkg stops if one is still missing */
  const char *argv[] = { "makepkg", "--force", "--noconfirm", "--nocolor", "--noprogressbar", NULL };
  /* (the packages in the build folder, wherever makepkg.conf puts them) */
  const char *env[]  = { "PKGDEST", dir, NULL, NULL };
  g_autoptr (GError) local_error = NULL;
  g_autofree char *pkgdest       = g_strdup_printf ("PKGDEST=%s", dir);
  const char *boxed_argv[]       = { "env", pkgdest, "makepkg", "--force", "--noconfirm", "--nocolor", "--noprogressbar", NULL };
  g_autoptr (GPtrArray) boxed    = NULL;

  /* (another system's AUR Support: built in the Arch container, in the
   * same folder, which the container sees as the home is shared) */
  if (package_manager () != PM_PACMAN)
    boxed = bz_distrobox_argv (BZ_BOX_ARCH, boxed_argv);

  if (!run_command_lines (boxed != NULL ? (const char *const *) boxed->pdata : argv, dir,
                          boxed != NULL ? NULL : env, log, pr != NULL ? makepkg_line : NULL, pr, cancellable, &local_error))
    {
      if (g_error_matches (local_error, G_IO_ERROR, G_IO_ERROR_FAILED))
        {
          const char *m = local_error->message;
          const char *r = strstr (m, " failed: ");

          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("Building failed: %s"), r != NULL ? r + 9 : m);
        }
      else
        g_propagate_error (error, g_steal_pointer (&local_error));
      return FALSE;
    }
  return TRUE;
}

/* The package file makepkg made for @name in @dir */
static char *
built_package (const char   *dir,
               const char   *name,
               GCancellable *cancellable,
               GError      **error)
{
  g_autofree char *output = NULL;
  g_auto (GStrv) lines    = NULL;
  const char *argv[]      = { "makepkg", "--packagelist", NULL };
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GSubprocess) subprocess       = NULL;

  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
  g_subprocess_launcher_setenv (launcher, "PKGDEST", dir, TRUE);
  g_subprocess_launcher_set_cwd (launcher, dir);
  subprocess = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (subprocess == NULL ||
      !g_subprocess_communicate_utf8 (subprocess, NULL, cancellable, &output, NULL, error))
    return NULL;

  lines = g_strsplit (output != NULL ? output : "", "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_autofree char *file = g_path_get_basename (g_strstrip (lines[i]));
      char            *ext  = strstr (file, ".pkg.tar");
      int              dashes = 0;

      if (ext == NULL)
        continue;
      *ext = '\0';
      /* name-pkgver-pkgrel-arch */
      for (char *p = ext; p > file && dashes < 3; p--)
        if (p[-1] == '-' && ++dashes == 3)
          p[-1] = '\0';
      if (dashes == 3 && g_strcmp0 (file, name) == 0 && g_file_test (lines[i], G_FILE_TEST_IS_REGULAR))
        return g_strdup (lines[i]);
    }
  g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
               _ ("The build made no package named %s"), name);
  return NULL;
}

/* Every package the build in @dir made (a split base makes several) */
static GPtrArray *
built_packages (const char   *dir,
                GCancellable *cancellable,
                GError      **error)
{
  g_autofree char *output = NULL;
  g_auto (GStrv) lines    = NULL;
  const char *argv[]      = { "makepkg", "--packagelist", NULL };
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GSubprocess) subprocess       = NULL;
  GPtrArray *packages                      = NULL;

  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
  g_subprocess_launcher_setenv (launcher, "PKGDEST", dir, TRUE);
  g_subprocess_launcher_set_cwd (launcher, dir);
  subprocess = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (subprocess == NULL ||
      !g_subprocess_communicate_utf8 (subprocess, NULL, cancellable, &output, NULL, error))
    return NULL;

  packages = g_ptr_array_new_with_free_func (g_free);
  lines    = g_strsplit (output != NULL ? output : "", "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    if (*g_strstrip (lines[i]) != '\0' && g_file_test (lines[i], G_FILE_TEST_IS_REGULAR))
      g_ptr_array_add (packages, g_strdup (lines[i]));
  if (packages->len == 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("The build in %s made no package"), dir);
      g_clear_pointer (&packages, g_ptr_array_unref);
    }
  return packages;
}

/* The PKGBUILD in @dir is still the one shown, whose SHA-256 is @sha256 */
static gboolean
same_pkgbuild (const char *dir,
               const char *sha256,
               const char *name,
               GError    **error)
{
  g_autofree char *pkgbuild = g_build_filename (dir, "PKGBUILD", NULL);
  g_autofree char *contents = NULL;
  g_autofree char *now_sha  = NULL;
  gsize            length   = 0;

  if (!g_file_get_contents (pkgbuild, &contents, &length, error))
    return FALSE;
  now_sha = g_compute_checksum_for_data (G_CHECKSUM_SHA256, (const guchar *) contents, length);
  if (g_strcmp0 (now_sha, sha256) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   _ ("The build script of %s changed after it was reviewed"), name);
      return FALSE;
    }
  return TRUE;
}

static gboolean
build_and_install (TransactionData               *data,
                   BzPacmanEntry                 *entry,
                   BzBackendTransactionOpPayload *op,
                   const char                    *helper,
                   GError                       **error)
{
  g_autofree char *dir      = NULL;
  g_autofree char *sha256   = NULL;
  g_autofree char *pkgbuild = NULL;
  g_autofree char *contents = NULL;
  g_autofree char *now_sha  = NULL;
  g_autofree char *log      = NULL;
  g_autofree char *package  = NULL;
  g_auto (GStrv) repo_deps  = NULL;
  g_auto (GStrv) replaces   = NULL;
  g_auto (GStrv) aur_dirs   = NULL;
  g_auto (GStrv) aur_shas   = NULL;
  gsize            length   = 0;
  g_autoptr (GPtrArray) ops = NULL;
  guint            n_aur    = 0;
  double           at       = 0.0;
  double           deps_w   = 0.0;
  double           aur_w    = 0.0;
  double           build_w  = 0.0;

  if (!bz_aur_review_take (bz_entry_get_unique_id (BZ_ENTRY (entry)), &dir, &repo_deps, &replaces,
                           &aur_dirs, &aur_shas, &sha256))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                   _ ("%s comes from the AUR: its build files have to be reviewed before it is built"),
                   bz_pacman_entry_get_name (entry));
      return FALSE;
    }

  /* the build script must still be the one shown */
  pkgbuild = g_build_filename (dir, "PKGBUILD", NULL);
  if (!g_file_get_contents (pkgbuild, &contents, &length, error))
    return FALSE;
  now_sha = g_compute_checksum_for_data (G_CHECKSUM_SHA256, (const guchar *) contents, length);
  if (g_strcmp0 (now_sha, sha256) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   _ ("The build script of %s changed after it was reviewed"),
                   bz_pacman_entry_get_name (entry));
      return FALSE;
    }

  /* (the Arch container, on another system: made when the review was, or
   * now) */
  if (package_manager () != PM_PACMAN &&
      !bz_distrobox_ensure (BZ_BOX_ARCH, NULL, NULL, data->cancellable, error))
    return FALSE;

  /* (the outline's shares: the repositories' dependencies a tenth, the
   * AUR's ones built first three tenths between them, the build itself the
   * rest but its install, the last tenth) */
  ops = g_ptr_array_new ();
  g_ptr_array_add (ops, op);
  n_aur  = aur_dirs != NULL ? g_strv_length (aur_dirs) : 0;
  at     = 0.0;
  deps_w = repo_deps != NULL && repo_deps[0] != NULL ? 0.1 : 0.0;
  aur_w  = n_aur > 0 ? 0.3 : 0.0;
  build_w = 0.9 - deps_w - aur_w;

  if (repo_deps != NULL && repo_deps[0] != NULL)
    {
      g_autoptr (GPtrArray) argv = g_ptr_array_new ();

      send_op (data, op, 0.0, _ ("Installing dependencies"));
      g_ptr_array_add (argv, (gpointer) "pkexec");
      /* (an automatic update: the helper, without a password) */
      if (helper != NULL)
        {
          g_ptr_array_add (argv, (gpointer) helper);
          g_ptr_array_add (argv, (gpointer) "deps");
        }
      else
        {
          g_ptr_array_add (argv, (gpointer) "pacman");
          g_ptr_array_add (argv, (gpointer) "-S");
          g_ptr_array_add (argv, (gpointer) "--needed");
          g_ptr_array_add (argv, (gpointer) "--noconfirm");
          g_ptr_array_add (argv, (gpointer) "--asdeps");
        }
      for (guint i = 0; repo_deps[i] != NULL; i++)
        g_ptr_array_add (argv, repo_deps[i]);
      g_ptr_array_add (argv, NULL);
      if (!run_aur_pacman (data, (const char *const *) argv->pdata, ops, _ ("Installing dependencies"), at, deps_w, error))
        return FALSE;
      at += deps_w;
    }

  /* the AUR packages it needs, deepest first, installed as dependencies */
  for (guint i = 0; aur_dirs != NULL && aur_dirs[i] != NULL; i++)
    {
      g_autofree char *base     = g_path_get_basename (aur_dirs[i]);
      g_autofree char *dep_log  = g_strdup_printf ("%s/../build-%s.log", aur_dirs[i], base);
      g_autofree char *status   = g_strdup_printf (_ ("Building %s"), base);
      g_autoptr (GPtrArray) pkgs = NULL;
      g_autoptr (GPtrArray) argv = g_ptr_array_new ();

      if (aur_shas == NULL || aur_shas[i] == NULL || !same_pkgbuild (aur_dirs[i], aur_shas[i], base, error))
        return FALSE;
      send_op (data, op, MAX (at, 0.0), status);
      {
        double   share = aur_w / n_aur;
        Progress pr    = { data, ops, status, at, share * 0.85, 0.0, 0, 0, 0 };

        if (!run_makepkg (aur_dirs[i], dep_log, &pr, data->cancellable, error))
          return FALSE;
        at += share * 0.85;
      }
      pkgs = built_packages (aur_dirs[i], data->cancellable, error);
      if (pkgs == NULL)
        return FALSE;
      g_ptr_array_add (argv, (gpointer) "pkexec");
      if (helper != NULL)
        {
          g_ptr_array_add (argv, (gpointer) helper);
          g_ptr_array_add (argv, (gpointer) "aur-install");
          g_ptr_array_add (argv, (gpointer) "--asdeps");
        }
      else
        {
          g_ptr_array_add (argv, (gpointer) "pacman");
          g_ptr_array_add (argv, (gpointer) "-U");
          g_ptr_array_add (argv, (gpointer) "--noconfirm");
          g_ptr_array_add (argv, (gpointer) "--asdeps");
        }
      for (guint j = 0; j < pkgs->len; j++)
        g_ptr_array_add (argv, g_ptr_array_index (pkgs, j));
      g_ptr_array_add (argv, NULL);
      if (!run_aur_pacman (data, (const char *const *) argv->pdata, ops, status, at, (aur_w / n_aur) * 0.15, error))
        return FALSE;
      at += (aur_w / n_aur) * 0.15;
    }

  send_op (data, op, MAX (at, 0.0), _ ("Building"));
  log = g_build_filename (dir, "..", "build.log", NULL);
  {
    Progress pr = { data, ops, _ ("Building"), at, build_w, 0.0, 0, 0, 0 };

    if (!run_makepkg (dir, log, &pr, data->cancellable, error))
      return FALSE;
    at += build_w;
  }

  package = built_package (dir, bz_pacman_entry_get_name (entry), data->cancellable, error);
  if (package == NULL)
    return FALSE;

  send_op (data, op, at, _ ("Installing"));
  {
    /* (the packages it replaces were shown in its review: pacman may
     * remove them, which --noconfirm alone refuses; --ask 4 says yes to
     * that question, ALPM_QUESTION_CONFLICT_PKG, and no other) */
    gboolean    replacing    = replaces != NULL && replaces[0] != NULL;
    const char *argv[]       = { "pkexec", "pacman", "-U", "--noconfirm", package, NULL };
    const char *argv_replace[] = { "pkexec", "pacman", "-U", "--noconfirm", "--ask", "4", package, NULL };
    const char *quiet[]        = { "pkexec", helper, "aur-install", package, NULL };
    const char *quiet_replace[] = { "pkexec", helper, "aur-install", "--replace", package, NULL };
    const char *const *chosen  = helper != NULL ? (replacing ? quiet_replace : quiet)
                                                : (replacing ? argv_replace : argv);

    if (!run_aur_pacman (data, chosen, ops, _ ("Installing"), at, 1.0 - at, error))
      return FALSE;
  }
  /* (in the Arch container: its apps put in the menu) */
  if (package_manager () != PM_PACMAN)
    {
      g_autoptr (GPtrArray) menus = bz_distrobox_export_apps (BZ_BOX_ARCH, bz_pacman_entry_get_name (entry), NULL);
    }
  return TRUE;
}

/* Builds and installs @entries, reviewed beforehand; done_kind says
 * whether they were installs or updates */
static void
run_aur_builds (TransactionData           *data,
                GPtrArray                 *entries,
                BzBackendNotificationKind  done_kind,
                GHashTable                *errored)
{
  for (guint i = 0; entries != NULL && i < entries->len; i++)
    {
      BzPacmanEntry *entry                          = g_ptr_array_index (entries, i);
      g_autoptr (BzBackendTransactionOpPayload) op = bz_backend_transaction_op_payload_new ();
      g_autoptr (GError) local_error               = NULL;

      bz_backend_transaction_op_payload_set_entry (op, BZ_ENTRY (entry));
      bz_backend_transaction_op_payload_set_name (op, bz_pacman_entry_get_name (entry));
      send_op (data, op, 0.0, NULL);

      /* (an automatic update of the AUR's, on Arch: through the helper) */
      if (!build_and_install (data, entry, op,
                              done_kind == BZ_BACKEND_NOTIFICATION_KIND_UPDATE_DONE && package_manager () == PM_PACMAN
                                  ? update_helper (TRUE)
                                  : NULL,
                              &local_error))
        {
          g_object_set_data_full (G_OBJECT (op), "error", g_strdup (local_error->message), g_free);
          g_hash_table_replace (errored, g_object_ref (entry), g_steal_pointer (&local_error));
          send_op (data, op, 1.0, NULL);
          continue;
        }

      send_op (data, op, 1.0, NULL);
      {
        /* (the Arch container's, on another system) */
        g_autoptr (GHashTable) local            = read_local_packages (package_manager () != PM_PACMAN, NULL, NULL);
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();
        const char *version = local != NULL ? g_hash_table_lookup (local, bz_pacman_entry_get_name (entry)) : NULL;

        bz_backend_notification_set_kind (notif, done_kind);
        bz_backend_notification_set_unique_id (notif, bz_entry_get_unique_id (BZ_ENTRY (entry)));
        if (version != NULL)
          bz_backend_notification_set_version (notif, version);
        send_notif_all (data->self, notif);
      }
    }
}

/* Removes the AUR's packages from the Arch container (another system's AUR
 * Support in a Container): their apps out of the menu first, then pacman
 * -Rs there, all at once */
static void
remove_box_aur (TransactionData *data,
                GPtrArray       *entries,
                GHashTable      *errored)
{
  g_autoptr (GPtrArray) argv     = NULL;
  g_autoptr (GPtrArray) ops      = NULL;
  g_autoptr (GError) local_error = NULL;
  gboolean ok                    = FALSE;

  if (entries == NULL || entries->len == 0)
    return;
  argv = g_ptr_array_new ();
  ops  = g_ptr_array_new_with_free_func (g_object_unref);
  for (const char *const *a = (const char *const[]) { "pkexec", "pacman", "-Rs", "--noconfirm", NULL }; *a != NULL; a++)
    g_ptr_array_add (argv, (gpointer) *a);
  for (guint i = 0; i < entries->len; i++)
    {
      BzPacmanEntry *entry                          = g_ptr_array_index (entries, i);
      g_autoptr (BzBackendTransactionOpPayload) op = bz_backend_transaction_op_payload_new ();

      bz_backend_transaction_op_payload_set_entry (op, BZ_ENTRY (entry));
      bz_backend_transaction_op_payload_set_name (op, bz_pacman_entry_get_name (entry));
      send_op (data, op, 0.0, NULL);
      send_op (data, op, 0.0, _ ("Removing"));
      g_ptr_array_add (ops, g_object_ref (op));
      bz_distrobox_unexport_apps (BZ_BOX_ARCH, bz_pacman_entry_get_name (entry));
      g_ptr_array_add (argv, (gpointer) bz_pacman_entry_get_name (entry));
    }
  g_ptr_array_add (argv, NULL);
  ok = run_aur_pacman (data, (const char *const *) argv->pdata, ops, _ ("Removing"), 0.0, 1.0, &local_error);

  for (guint i = 0; i < entries->len; i++)
    {
      BzPacmanEntry                 *entry = g_ptr_array_index (entries, i);
      BzBackendTransactionOpPayload *op    = g_ptr_array_index (ops, i);

      if (!ok)
        {
          g_object_set_data_full (G_OBJECT (op), "error", g_strdup (local_error->message), g_free);
          g_hash_table_replace (errored, g_object_ref (entry), g_error_copy (local_error));
          send_op (data, op, 1.0, NULL);
          continue;
        }
      send_op (data, op, 1.0, NULL);
      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

        bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REMOVE_DONE);
        bz_backend_notification_set_unique_id (notif, bz_entry_get_unique_id (BZ_ENTRY (entry)));
        send_notif_all (data->self, notif);
      }
    }
}

/* snapd's progress on one snap, told to its install button */
typedef struct
{
  TransactionData               *data;
  BzBackendTransactionOpPayload *op;
  const char                    *status;
  double                         last;
} SnapProgress;

static void
snap_progress (double      fraction,
               const char *status,
               gpointer    user_data)
{
  SnapProgress *pr = user_data;
  double        at = CLAMP (fraction, 0.01, 0.99);

  if (at <= pr->last + 0.004)
    return;
  pr->last = at;
  send_op (pr->data, pr->op, at, pr->status);
}

/* Installs, updates and removes snaps, one by one, through snapd (which
 * asks for the password itself, as `snap install` does) */
static void
run_snaps (TransactionData *data,
           GPtrArray       *installs,
           GPtrArray       *updates,
           GPtrArray       *removals,
           GHashTable      *errored)
{
  const struct
  {
    GPtrArray                *entries;
    const char               *action;
    const char               *status;
    BzBackendNotificationKind done;
  } steps[] = {
    { installs, "install", _ ("Installing"), BZ_BACKEND_NOTIFICATION_KIND_INSTALL_DONE },
    { updates, "refresh", _ ("Updating"), BZ_BACKEND_NOTIFICATION_KIND_UPDATE_DONE },
    { removals, "remove", _ ("Removing"), BZ_BACKEND_NOTIFICATION_KIND_REMOVE_DONE },
  };

  for (guint s = 0; s < G_N_ELEMENTS (steps); s++)
    for (guint i = 0; steps[s].entries != NULL && i < steps[s].entries->len; i++)
      {
        BzPacmanEntry *entry                          = g_ptr_array_index (steps[s].entries, i);
        const char    *name                           = bz_pacman_entry_get_name (entry);
        g_autoptr (BzBackendTransactionOpPayload) op = bz_backend_transaction_op_payload_new ();
        g_autoptr (GError) local_error                = NULL;
        SnapProgress pr                               = { data, op, steps[s].status, 0.0 };

        bz_backend_transaction_op_payload_set_entry (op, BZ_ENTRY (entry));
        bz_backend_transaction_op_payload_set_name (op, name);
        send_op (data, op, 0.0, NULL);
        send_op (data, op, 0.0, steps[s].status);

        if (!bz_snap_change (name, steps[s].action, snap_progress, &pr, data->cancellable, &local_error))
          {
            g_object_set_data_full (G_OBJECT (op), "error", g_strdup (local_error->message), g_free);
            g_hash_table_replace (errored, g_object_ref (entry), g_error_copy (local_error));
            send_op (data, op, 1.0, NULL);
            continue;
          }
        send_op (data, op, 1.0, NULL);
        {
          g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();
          g_autofree char *version                = steps[s].done != BZ_BACKEND_NOTIFICATION_KIND_REMOVE_DONE
                                                        ? bz_snap_installed_version (name)
                                                        : NULL;

          bz_backend_notification_set_kind (notif, steps[s].done);
          bz_backend_notification_set_unique_id (notif, bz_entry_get_unique_id (BZ_ENTRY (entry)));
          if (version != NULL)
            bz_backend_notification_set_version (notif, version);
          send_notif_all (data->self, notif);
        }
      }
}

/* Removes AppImages: the file is deleted, with the menu entry and icon
 * Flamingo Files made for it; no password asked (they are the user's) */
static void
remove_appimages (TransactionData *data,
                  GPtrArray       *entries,
                  GHashTable      *errored)
{
  g_autofree char *apps  = bz_appimage_dir ();
  g_autofree char *icons = g_build_filename (g_get_user_data_dir (), "icons", "teku", NULL);
  gboolean menu_changed  = FALSE;

  for (guint i = 0; entries != NULL && i < entries->len; i++)
    {
      BzPacmanEntry *entry                          = g_ptr_array_index (entries, i);
      g_autoptr (BzBackendTransactionOpPayload) op = bz_backend_transaction_op_payload_new ();
      g_autofree char *path                         = g_build_filename (apps, bz_pacman_entry_get_name (entry), NULL);
      g_autofree char *menu                         = appimage_menu_entry (path);

      bz_backend_transaction_op_payload_set_entry (op, BZ_ENTRY (entry));
      bz_backend_transaction_op_payload_set_name (op, bz_pacman_entry_get_name (entry));
      /* (told first, then how it goes: an operation first heard of at its
       * end is taken as begun and never ended, and shown as cancelled) */
      send_op (data, op, 0.0, NULL);
      send_op (data, op, 0.0, _ ("Removing"));

      /* (only a file in ~/Applications, never through a link elsewhere) */
      if (g_file_test (path, G_FILE_TEST_EXISTS) && g_unlink (path) != 0)
        {
          int err = errno;
          g_autoptr (GError) error = g_error_new (G_IO_ERROR, g_io_error_from_errno (err),
                                                  _ ("Could not delete %s: %s"), path, g_strerror (err));

          g_object_set_data_full (G_OBJECT (op), "error", g_strdup (error->message), g_free);
          g_hash_table_replace (errored, g_object_ref (entry), g_steal_pointer (&error));
          send_op (data, op, 1.0, NULL);
          continue;
        }
      if (menu != NULL)
        {
          g_autoptr (GKeyFile) keys = g_key_file_new ();
          g_autofree char *icon     = NULL;

          if (g_key_file_load_from_file (keys, menu, G_KEY_FILE_NONE, NULL))
            icon = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_ICON, NULL);
          if (icon != NULL && g_str_has_prefix (icon, icons))
            g_unlink (icon);
          g_unlink (menu);
          menu_changed = TRUE;
        }
      send_op (data, op, 1.0, NULL);
      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

        bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REMOVE_DONE);
        bz_backend_notification_set_unique_id (notif, bz_entry_get_unique_id (BZ_ENTRY (entry)));
        send_notif_all (data->self, notif);
      }
    }
  if (menu_changed)
    {
      g_autofree char *menu_dir = g_build_filename (g_get_user_data_dir (), "applications", NULL);
      const char *argv[]        = { "update-desktop-database", menu_dir, NULL };

      g_spawn_sync (NULL, (char **) argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                    NULL, NULL, NULL, NULL, NULL, NULL);
    }
}

typedef struct
{
  TransactionData               *data;
  BzBackendTransactionOpPayload *op;
  int                            last;
} AppImageProgress;

static void
appimage_progress (double   fraction,
                   gpointer user_data)
{
  AppImageProgress *pr = user_data;
  int               at = (int) (fraction * 100);

  /* (each whole percent once) */
  if (at == pr->last)
    return;
  pr->last = at;
  send_op (pr->data, pr->op, fraction, _ ("Downloading"));
}

/* Updates AppImages: the newer build the look for updates found (looked
 * for again when it is not known) fetched, checked and put in place, under
 * its own name; the menu entry Flamingo Files made follows it there. No
 * password asked (they are the user's). */
static void
update_appimages (TransactionData *data,
                  GPtrArray       *entries,
                  GHashTable      *errored)
{
  BzPacmanInstance *self          = data->self;
  g_autofree char *apps           = bz_appimage_dir ();
  g_autoptr (SoupSession) session = NULL;
  gboolean menu_changed           = FALSE;

  for (guint i = 0; entries != NULL && i < entries->len; i++)
    {
      BzPacmanEntry *entry                          = g_ptr_array_index (entries, i);
      const char    *file                           = bz_pacman_entry_get_name (entry);
      g_autoptr (BzBackendTransactionOpPayload) op = bz_backend_transaction_op_payload_new ();
      g_autofree char *path                         = g_build_filename (apps, file, NULL);
      g_autofree char *menu                         = appimage_menu_entry (path);
      g_autofree char *now_at                       = NULL;
      g_autoptr (BzAppImageUpdate) update           = NULL;
      g_autoptr (GError) local_error                = NULL;
      AppImageProgress pr                           = { data, op, -1 };

      bz_backend_transaction_op_payload_set_entry (op, BZ_ENTRY (entry));
      bz_backend_transaction_op_payload_set_name (op, file);
      send_op (data, op, 0.0, NULL);
      send_op (data, op, 0.0, _ ("Updating"));

      if (session == NULL)
        {
          session = soup_session_new ();
          soup_session_set_user_agent (session, "Flamingo-Store");
        }
      g_mutex_lock (&self->appimage_mutex);
      {
        g_autofree char *key = NULL;
        gpointer         was = NULL;

        if (g_hash_table_steal_extended (self->appimage_updates, file, (gpointer *) &key, &was))
          update = was;
      }
      g_hash_table_remove (self->appimage_checked, file);
      g_mutex_unlock (&self->appimage_mutex);
      if (update == NULL && bz_appimage_check (session, path, &update, data->cancellable, &local_error) && update == NULL)
        g_set_error (&local_error, G_IO_ERROR, G_IO_ERROR_EXISTS, _ ("%s is up to date"), file);
      if (update != NULL)
        now_at = bz_appimage_apply (session, path, update, appimage_progress, &pr, data->cancellable, &local_error);

      if (now_at == NULL)
        {
          g_object_set_data_full (G_OBJECT (op), "error", g_strdup (local_error->message), g_free);
          g_hash_table_replace (errored, g_object_ref (entry), g_steal_pointer (&local_error));
          send_op (data, op, 1.0, NULL);
          continue;
        }
      /* (moved to its new name: the menu entry says it, and runs it) */
      if (g_strcmp0 (now_at, path) != 0 && menu != NULL)
        {
          g_autofree char *contents = NULL;

          if (g_file_get_contents (menu, &contents, NULL, NULL))
            {
              g_autoptr (GString) moved = g_string_new (contents);

              g_string_replace (moved, path, now_at, 0);
              if (g_file_set_contents (menu, moved->str, moved->len, NULL))
                menu_changed = TRUE;
            }
        }
      send_op (data, op, 1.0, NULL);
      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

        bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_UPDATE_DONE);
        bz_backend_notification_set_unique_id (notif, bz_entry_get_unique_id (BZ_ENTRY (entry)));
        send_notif_all (self, notif);
      }
    }
  if (menu_changed)
    {
      g_autofree char *menu_dir = g_build_filename (g_get_user_data_dir (), "applications", NULL);
      const char *argv[]        = { "update-desktop-database", menu_dir, NULL };

      g_spawn_sync (NULL, (char **) argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                    NULL, NULL, NULL, NULL, NULL, NULL);
    }
}

typedef struct
{
  TransactionData               *data;
  BzBackendTransactionOpPayload *op;
  char                          *status;
} GithubProgress;

static void
github_progress (double      fraction,
                 const char *status,
                 gpointer    user_data)
{
  GithubProgress *pr = user_data;

  /* (no word: the one before, still) */
  if (status != NULL)
    g_set_str (&pr->status, status);
  send_op (pr->data, pr->op, fraction, pr->status != NULL ? pr->status : _ ("Downloading"));
}

/* The apps from GitHub repositories: installed (the release and file the
 * entry came with), updated (to the release the look for updates found,
 * or the newest) or removed; told as the other kinds are */
static void
run_github (TransactionData *data,
            GPtrArray       *installs,
            GPtrArray       *updates,
            GPtrArray       *removals,
            GHashTable      *errored)
{
  BzPacmanInstance *self          = data->self;
  const char       *native        = bz_pacman_instance_native_format ();
  g_autoptr (SoupSession) session = NULL;
  g_autoptr (GPtrArray) fresh     = g_ptr_array_new_with_free_func (g_free);

  session = soup_session_new ();
  soup_session_set_user_agent (session, "Flamingo-Store");

  for (guint w = 0; w < 3; w++)
    {
      GPtrArray *list = w == 0 ? installs : w == 1 ? updates : removals;

      for (guint i = 0; list != NULL && i < list->len; i++)
        {
          BzPacmanEntry *entry                          = g_ptr_array_index (list, i);
          const char    *key                            = bz_pacman_entry_get_name (entry);
          g_autoptr (BzBackendTransactionOpPayload) op = bz_backend_transaction_op_payload_new ();
          g_autoptr (BzGithubApp) was                   = bz_github_apps_find (key);
          g_autoptr (BzGithubApp) now                   = NULL;
          g_autoptr (BzGithubRelease) release           = NULL;
          g_autoptr (GError) local_error                = NULL;
          GithubProgress pr                             = { data, op, NULL };
          BzBackendNotificationKind done                = BZ_BACKEND_NOTIFICATION_KIND_INSTALL_DONE;
          gboolean ok                                   = FALSE;

          bz_backend_transaction_op_payload_set_entry (op, BZ_ENTRY (entry));
          bz_backend_transaction_op_payload_set_name (op, key);

          if (w == 2)
            {
              done = BZ_BACKEND_NOTIFICATION_KIND_REMOVE_DONE;
              send_op (data, op, 0.0, NULL);
              send_op (data, op, 0.0, _ ("Removing"));
              if (was == NULL)
                g_set_error (&local_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("%s is not installed"), key);
              else
                ok = bz_github_remove (was, native, data->cancellable, &local_error);
            }
          else
            {
              const BzGithubAsset *asset      = NULL;
              gboolean             prerelease = was != NULL ? was->prerelease : FALSE;
              gboolean             game       = was != NULL ? was->game : FALSE;

              send_op (data, op, 0.0, NULL);
              send_op (data, op, 0.0, w == 0 ? _ ("Installing") : _ ("Updating"));
              if (w == 0)
                {
                  const BzGithubRelease *given = g_object_get_data (G_OBJECT (entry), "flamingo-github-release");
                  const char            *name  = g_object_get_data (G_OBJECT (entry), "flamingo-github-asset");

                  prerelease = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (entry), "flamingo-github-prerelease"));
                  game       = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (entry), "flamingo-github-game"));
                  if (given != NULL)
                    {
                      release = github_release_copy (given);
                      for (guint a = 0; a < release->assets->len && asset == NULL; a++)
                        if (g_strcmp0 (((BzGithubAsset *) g_ptr_array_index (release->assets, a))->name, name) == 0)
                          asset = g_ptr_array_index (release->assets, a);
                    }
                }
              else
                {
                  done = BZ_BACKEND_NOTIFICATION_KIND_UPDATE_DONE;
                  g_mutex_lock (&self->appimage_mutex);
                  {
                    g_autofree char *k = NULL;
                    gpointer         v = NULL;

                    if (g_hash_table_steal_extended (self->github_updates, key, (gpointer *) &k, &v))
                      release = v;
                  }
                  g_hash_table_remove (self->github_checked, key);
                  g_mutex_unlock (&self->appimage_mutex);
                  if (release == NULL && was != NULL)
                    release = bz_github_fetch (session, was->owner, was->repo, was->prerelease, native,
                                               data->cancellable, &local_error);
                  if (release != NULL && was != NULL)
                    asset = bz_github_release_match (release, was);
                }
              if (asset == NULL && local_error == NULL)
                g_set_error (&local_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                             w == 0 ? _ ("The release’s file is no longer there")
                                    : _ ("The newest release has no file of this kind"));
              if (asset != NULL)
                {
                  /* (a local file of one installed already: in its place, as an update) */
                  gboolean again = w == 0 && was != NULL && bz_github_app_is_local (was) && was->kind == asset->kind;

                  now = bz_github_install (session, release, asset, w == 1 || again ? was : NULL, prerelease, game, native,
                                           github_progress, &pr, data->cancellable, &local_error);
                  ok  = now != NULL;
                }
            }
          g_free (pr.status);

          if (!ok)
            {
              g_object_set_data_full (G_OBJECT (op), "error", g_strdup (local_error->message), g_free);
              g_hash_table_replace (errored, g_object_ref (entry), g_steal_pointer (&local_error));
              send_op (data, op, 1.0, NULL);
              continue;
            }
          send_op (data, op, 1.0, NULL);

          /* (the entry as it is now, then what happened to it) */
          if (now != NULL)
            {
              g_autoptr (BzEntry) shown = github_entry (now);

              if (shown != NULL)
                {
                  g_autoptr (BzBackendNotification) tell  = bz_backend_notification_new ();
                  g_autoptr (BzBackendNotification) entry_n = bz_backend_notification_new ();

                  bz_backend_notification_set_kind (tell, BZ_BACKEND_NOTIFICATION_KIND_TELL_INCOMING);
                  bz_backend_notification_set_n_incoming (tell, 1);
                  send_notif_all (self, tell);
                  bz_backend_notification_set_kind (entry_n, BZ_BACKEND_NOTIFICATION_KIND_REPLACE_ENTRY);
                  bz_backend_notification_set_entry (entry_n, shown);
                  send_notif_all (self, entry_n);
                }
            }
          if (done == BZ_BACKEND_NOTIFICATION_KIND_INSTALL_DONE)
            g_ptr_array_add (fresh, g_strdup (bz_entry_get_unique_id (BZ_ENTRY (entry))));
          else
            {
              g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

              bz_backend_notification_set_kind (notif, done);
              bz_backend_notification_set_unique_id (notif, bz_entry_get_unique_id (BZ_ENTRY (entry)));
              if (now != NULL)
                bz_backend_notification_set_version (notif, now->tag != NULL ? now->tag : "");
              send_notif_all (self, notif);
            }
        }
    }
  /* (installed: told once the entries are in the store's cache) */
  if (fresh->len > 0)
    {
      AppImagesAdded *added = g_new0 (AppImagesAdded, 1);

      added->self = g_object_ref (self);
      added->ids  = g_steal_pointer (&fresh);
      g_timeout_add (1500, appimages_installed, added);
    }
}

/* ------------------------------------------------------------------ */
/* Flamingo itself, on a Flamingo desktop: its git checkout in pleamar's
 * folder, which `flamingo update` brings up to date (and pleamar to the
 * version it is made for, and what the new version needs: installer.sh
 * --update). Listed when its branch is behind the one it follows; a
 * checkout with changes of its own is not (`flamingo update` leaves it). */

#define FLAMINGO_CHECK_SECONDS (60 * 60)

static char *
flamingo_dir (void)
{
  g_autofree char *dir  = g_build_filename (g_get_user_config_dir (), "pleamar", "shells", "flamingo", NULL);
  g_autofree char *real = realpath (dir, NULL);
  g_autofree char *git  = real != NULL ? g_build_filename (real, ".git", NULL) : NULL;

  return git != NULL && g_file_test (git, G_FILE_TEST_EXISTS) ? g_steal_pointer (&real) : NULL;
}

static char *
git_out (const char *dir, const char *const *args, GCancellable *cancellable)
{
  g_autoptr (GPtrArray) argv = g_ptr_array_new ();
  g_autofree char *output    = NULL;

  g_ptr_array_add (argv, (gpointer) "git");
  g_ptr_array_add (argv, (gpointer) "-C");
  g_ptr_array_add (argv, (gpointer) dir);
  for (guint i = 0; args[i] != NULL; i++)
    g_ptr_array_add (argv, (gpointer) args[i]);
  g_ptr_array_add (argv, NULL);
  if (!run_command ((const char *const *) argv->pdata, &output, cancellable, NULL) || output == NULL)
    return NULL;
  return g_strdup (g_strstrip (output));
}

static void
add_flamingo_update (GPtrArray *ids, GCancellable *cancellable)
{
  g_autofree char *dir       = flamingo_dir ();
  g_autofree char *stamp     = NULL;
  g_autofree char *dirty     = NULL;
  g_autofree char *count     = NULL;
  g_autofree char *from      = NULL;
  g_autofree char *to        = NULL;
  GStatBuf         st        = { 0 };
  const char *status[]       = { "status", "--porcelain", "--untracked-files=no", NULL };
  const char *behind[]       = { "rev-list", "--count", "HEAD..@{u}", NULL };
  const char *head[]         = { "rev-parse", "--short", "HEAD", NULL };
  const char *upstream[]     = { "rev-parse", "--short", "@{u}", NULL };

  if (dir == NULL || !g_find_program_in_path ("git"))
    return;
  /* (fetched at most once an hour; git never asks for a password here) */
  stamp = g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "flamingo-fetched", NULL);
  if (g_stat (stamp, &st) != 0 || (time (NULL) - st.st_mtime) > FLAMINGO_CHECK_SECONDS)
    {
      const char *fetch[] = { "env", "GIT_TERMINAL_PROMPT=0", "GIT_ASKPASS=true", "SSH_ASKPASS=true",
                              "git", "-C", dir, "fetch", "--quiet", NULL };

      if (run_command (fetch, NULL, cancellable, NULL))
        g_file_set_contents (stamp, "", 0, NULL);
    }
  dirty = git_out (dir, status, cancellable);
  if (dirty == NULL || *dirty != '\0')
    return;
  count = git_out (dir, behind, cancellable);
  if (count == NULL || g_ascii_strtoull (count, NULL, 10) == 0)
    return;
  from = git_out (dir, head, cancellable);
  to   = git_out (dir, upstream, cancellable);
  g_ptr_array_add (ids, g_strdup_printf (BZ_PACMAN_FLAMINGO_UPDATE_PREFIX "%s::%s::%s", count,
                                         from != NULL ? from : "?", to != NULL ? to : "?"));
}

/* `flamingo update`, as the user: what it says shown as it goes. With no
 * terminal its sudo asks for nothing: what needs a password (a new package
 * Flamingo needs) is left for `flamingo update` in a terminal, and it says
 * so */
static void
flamingo_line (const char *line, gpointer user_data)
{
  gpointer *pr                         = user_data;
  TransactionData *data                = pr[0];
  BzBackendTransactionOpPayload *op    = pr[1];
  double          *progress            = pr[2];
  const char      *text                = line;

  /* ("flamingo · getting the latest version…", the installer's "▸ step") */
  if (g_str_has_prefix (text, "\033[1;35mflamingo\033[0m · "))
    text += strlen ("\033[1;35mflamingo\033[0m · ");
  else if (g_str_has_prefix (text, "▸ "))
    text += strlen ("▸ ");
  else
    return;
  *progress = MIN (0.95, *progress + (1.0 - *progress) * 0.12);
  send_op (data, op, *progress, text);
}

static void
run_flamingo_update (TransactionData *data,
                     GPtrArray       *entries,
                     GHashTable      *errored)
{
  g_autofree char *dir  = NULL;
  g_autofree char *cmd  = NULL;
  g_autofree char *cli  = NULL;
  g_autofree char *log  = NULL;

  if (entries == NULL || entries->len == 0)
    return;
  dir = flamingo_dir ();
  cmd = g_find_program_in_path ("flamingo");
  cli = dir != NULL ? g_build_filename (dir, "tools", "flamingo-cli.sh", NULL) : NULL;
  log = g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "flamingo-update.log", NULL);

  for (guint i = 0; i < entries->len; i++)
    {
      BzPacmanEntry *entry                          = g_ptr_array_index (entries, i);
      g_autoptr (BzBackendTransactionOpPayload) op = bz_backend_transaction_op_payload_new ();
      g_autoptr (GError) local_error                = NULL;
      double           progress                     = 0.0;
      gpointer         pr[]                         = { data, op, &progress };
      const char      *with_cmd[]                   = { "flamingo", "update", NULL };
      const char      *with_cli[]                   = { "sh", cli, "update", NULL };
      const char      *env[]                        = { "GIT_TERMINAL_PROMPT", "0", "SUDO_ASKPASS", "/bin/false", NULL };

      bz_backend_transaction_op_payload_set_entry (op, BZ_ENTRY (entry));
      bz_backend_transaction_op_payload_set_name (op, "Flamingo");
      send_op (data, op, 0.0, NULL);
      send_op (data, op, 0.0, _ ("Updating"));
      if (cmd == NULL && (cli == NULL || !g_file_test (cli, G_FILE_TEST_EXISTS)))
        local_error = g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("The flamingo command was not found"));
      else
        run_command_lines (cmd != NULL ? with_cmd : with_cli, NULL, env, log, flamingo_line, pr,
                           data->cancellable, &local_error);
      if (local_error != NULL)
        {
          g_object_set_data_full (G_OBJECT (op), "error", g_strdup (local_error->message), g_free);
          g_hash_table_replace (errored, g_object_ref (entry), g_error_copy (local_error));
          send_op (data, op, 1.0, NULL);
          continue;
        }
      send_op (data, op, 1.0, NULL);
      {
        g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

        bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_UPDATE_DONE);
        bz_backend_notification_set_unique_id (notif, bz_entry_get_unique_id (BZ_ENTRY (entry)));
        send_notif_all (data->self, notif);
      }
    }
}

static DexFuture *
transaction_fiber (TransactionData *data)
{
  g_autoptr (GHashTable) errored      = NULL;
  g_autoptr (GPtrArray) installs      = NULL;
  g_autoptr (GPtrArray) aur_installs  = NULL;
  g_autoptr (GPtrArray) updates       = NULL;
  g_autoptr (GPtrArray) aur_updates   = NULL;
  g_autoptr (GPtrArray) removals      = NULL;
  g_autoptr (GPtrArray) appimages     = NULL;
  g_autoptr (GPtrArray) appimage_updates = NULL;
  g_autoptr (GPtrArray) box_removals     = NULL;
  g_autoptr (GPtrArray) github_installs  = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GPtrArray) github_updates   = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GPtrArray) github_removals  = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GPtrArray) snap_installs    = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GPtrArray) snap_updates     = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GPtrArray) snap_removals    = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GPtrArray) flamingo_updates = g_ptr_array_new_with_free_func (g_object_unref);
  const char *install_args[]          = { "pacman", "-S", "--noconfirm", "--needed", NULL };
  const char *update_args[]           = { "pacman", "-Syu", "--noconfirm", NULL };
  const char *remove_args[]           = { "pacman", "-Rs", "--noconfirm", NULL };
  /* (APT's without a terminal: debconf asks nothing, the changed
   * configuration files kept; its status lines read for the progress) */
#define APT_GET "env", "DEBIAN_FRONTEND=noninteractive", "apt-get", "--yes", "--quiet", \
                "-o", "APT::Status-Fd=1", "-o", "Dpkg::Options::=--force-confdef", "-o", "Dpkg::Options::=--force-confold"
  const char *apt_install[]           = { APT_GET, "install", NULL };
  const char *apt_update[]            = { APT_GET, "install", "--only-upgrade", NULL };
  const char *apt_remove[]            = { APT_GET, "remove", NULL };
#undef APT_GET
  const char *dnf_install[]           = { "dnf", "--assumeyes", "install", NULL };
  const char *dnf_update[]            = { "dnf", "--assumeyes", "upgrade", NULL };
  const char *dnf_remove[]            = { "dnf", "--assumeyes", "remove", NULL };
  const char *zypper_install[]        = { "zypper", "--non-interactive", "install", "--auto-agree-with-licenses", NULL };
  const char *zypper_update[]         = { "zypper", "--non-interactive", "update", "--auto-agree-with-licenses", NULL };
  const char *zypper_remove[]         = { "zypper", "--non-interactive", "remove", NULL };
  const char *const *install_cmd      = install_args;
  const char *const *update_cmd       = update_args;
  const char *const *remove_cmd       = remove_args;

  /* (the others update only the packages asked for: they allow it) */
  switch (package_manager ())
    {
    case PM_APT:
      install_cmd = apt_install, update_cmd = apt_update, remove_cmd = apt_remove;
      break;
    case PM_DNF:
      install_cmd = dnf_install, update_cmd = dnf_update, remove_cmd = dnf_remove;
      break;
    case PM_ZYPPER:
      install_cmd = zypper_install, update_cmd = zypper_update, remove_cmd = zypper_remove;
      break;
    default:
      break;
    }

  errored = g_hash_table_new_full (g_direct_hash, g_direct_equal,
                                   g_object_unref, (GDestroyNotify) g_error_free);

  aur_installs = g_ptr_array_new_with_free_func (g_object_unref);
  /* (the apps from GitHub repositories apart: their own releases' files) */
  {
    g_autoptr (GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

    for (guint i = 0; data->installs != NULL && i < data->installs->len; i++)
      {
        BzPacmanEntry *entry = g_ptr_array_index (data->installs, i);

        g_ptr_array_add (bz_pacman_entry_is_github (entry) ? github_installs
                         : bz_pacman_entry_is_snap (entry) ? snap_installs
                                                           : packages,
                         g_object_ref (entry));
      }
    installs = repository_entries (packages, aur_installs, errored);
  }
  aur_updates = g_ptr_array_new_with_free_func (g_object_unref);
  /* (the AppImages' apart: they are the user's files, no package's) */
  appimage_updates = g_ptr_array_new_with_free_func (g_object_unref);
  {
    g_autoptr (GPtrArray) packages = g_ptr_array_new_with_free_func (g_object_unref);

    for (guint i = 0; data->updates != NULL && i < data->updates->len; i++)
      {
        BzPacmanEntry *entry = g_ptr_array_index (data->updates, i);

        g_ptr_array_add (bz_pacman_entry_is_flamingo_update (BZ_ENTRY (entry)) ? flamingo_updates
                         : bz_pacman_entry_is_appimage (entry)  ? appimage_updates
                         : bz_pacman_entry_is_github (entry) ? github_updates
                         : bz_pacman_entry_is_snap (entry)   ? snap_updates
                                                             : packages,
                         g_object_ref (entry));
      }
    updates = repository_entries (packages, aur_updates, errored);
  }
  removals = g_ptr_array_new_with_free_func (g_object_unref);
  appimages = g_ptr_array_new_with_free_func (g_object_unref);
  box_removals = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; data->removals != NULL && i < data->removals->len; i++)
    {
      BzPacmanEntry *entry = g_ptr_array_index (data->removals, i);

      if (bz_pacman_entry_is_snap (entry))
        {
          g_ptr_array_add (snap_removals, g_object_ref (entry));
          continue;
        }
      /* (installed by hand: not the Store's to remove) */
      if (bz_pacman_entry_is_desktop (entry))
        {
          g_hash_table_replace (
              errored, g_object_ref (entry),
              g_error_new (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                           _ ("%s was installed by hand: update or remove it the way it was installed"),
                           bz_pacman_entry_get_name (entry)));
          continue;
        }
      /* (another system's AUR packages: the Arch container's) */
      g_ptr_array_add (bz_pacman_entry_is_appimage (entry)  ? appimages
                       : bz_pacman_entry_is_github (entry) ? github_removals
                       : (bz_pacman_entry_is_aur (entry) && !bz_pacman_entry_is_local (entry) &&
                          package_manager () != PM_PACMAN)  ? box_removals
                                                           : removals,
                       g_object_ref (entry));
    }

  run_operation (data, installs, install_cmd, BZ_BACKEND_NOTIFICATION_KIND_INSTALL_DONE, _ ("Installing"), errored);
  run_aur_builds (data, aur_installs, BZ_BACKEND_NOTIFICATION_KIND_INSTALL_DONE, errored);
  /* (automatic updates on: the helper, which its polkit rule lets update
   * the installed packages without a password) */
  {
    const char *helper           = update_helper (FALSE);
    const char *helper_update[]  = { helper, "update", NULL };

    run_operation (data, updates, helper != NULL ? helper_update : update_cmd,
                   BZ_BACKEND_NOTIFICATION_KIND_UPDATE_DONE, _ ("Updating"), errored);
  }
  /* (after the system's, so they build against its new libraries) */
  run_aur_builds (data, aur_updates, BZ_BACKEND_NOTIFICATION_KIND_UPDATE_DONE, errored);
  run_operation (data, removals, remove_cmd, BZ_BACKEND_NOTIFICATION_KIND_REMOVE_DONE, _ ("Removing"), errored);
  remove_box_aur (data, box_removals, errored);
  remove_appimages (data, appimages, errored);
  update_appimages (data, appimage_updates, errored);
  run_github (data, github_installs, github_updates, github_removals, errored);
  run_snaps (data, snap_installs, snap_updates, snap_removals, errored);
  /* (last: Flamingo after the packages it runs on) */
  run_flamingo_update (data, flamingo_updates, errored);

  return dex_future_new_take_boxed (G_TYPE_HASH_TABLE, g_steal_pointer (&errored));
}

/* ------------------------------------------------------------------ */
/* searching the AUR */

#define AUR_SEARCH_MAX 40

BZ_DEFINE_DATA (
    search,
    Search,
    {
      BzPacmanInstance *self;
      char            **terms;
    },
    BZ_RELEASE_DATA (self, g_object_unref);
    BZ_RELEASE_DATA (terms, g_strfreev))

typedef struct
{
  const char *line;
  gsize       len;
  int         rank;
  double      popularity;
} AurMatch;

static gint
aur_match_cmp (gconstpointer a,
               gconstpointer b)
{
  const AurMatch *ma = a;
  const AurMatch *mb = b;

  if (ma->rank != mb->rank)
    return ma->rank - mb->rank;
  return ma->popularity < mb->popularity ? 1 : ma->popularity > mb->popularity ? -1 : 0;
}

/* How well a line's package name answers @terms: 0 it is the name searched,
 * 1 it starts with it, 2 the name has every term, 3 only the description
 * has them. The name first, so a little-known package someone types the
 * name of is not pushed out by popular ones that merely mention it. */
static int
aur_match_rank (const char *line,
                gsize       len,
                char      **terms)
{
  const char      *tab  = memchr (line, '\t', len);
  g_autofree char *name = g_ascii_strdown (line, tab != NULL ? (gsize) (tab - line) : len);
  g_autofree char *all  = g_strjoinv (" ", terms);
  gboolean         every = TRUE;

  if (g_strcmp0 (name, all) == 0)
    return 0;
  if (terms[0] != NULL && g_str_has_prefix (name, terms[0]))
    return 1;
  for (guint i = 0; terms[i] != NULL; i++)
    if (strstr (name, terms[i]) == NULL)
      every = FALSE;
  return every ? 2 : 3;
}

/* Whether the name or the description of a line of the list has every
 * term, in any case */
static gboolean
line_matches (const char *line,
              gsize       len,
              char      **terms)
{
  g_autofree char *down = g_ascii_strdown (line, len);

  for (guint i = 0; terms[i] != NULL; i++)
    if (strstr (down, terms[i]) == NULL)
      return FALSE;
  return TRUE;
}

/* The AUR's packages a search finds which are no entry yet (of no app the
 * catalogues know, nor installed), the most popular first: they become
 * entries, sent as the refresh sends them, so the application adds their
 * groups and the search finds them when it runs again. Resolves to how many
 * were sent. */
static int
search_aur_run (SearchData *data)
{
  gboolean          apps_only     = TRUE;
  BzPacmanInstance *self          = data->self;
  g_autofree char *filename       = aur_meta_filename ();
  g_autofree char *apps_path      = app_ids_filename ();
  g_autofree char *apps           = NULL;
  g_autoptr (GHashTable) known    = NULL;
  g_autoptr (GMappedFile) meta    = NULL;
  g_autoptr (GArray) matches      = NULL;
  g_autoptr (GPtrArray) entries   = NULL;
  const char *contents            = NULL;
  const char *end                 = NULL;

  /* (nobody listening yet, at the store's start: what it sent would be
   * lost, and never sent again; -1 says to ask again) */
  {
    guint n_channels = 0;

    g_mutex_lock (&self->notif_mutex);
    n_channels = self->notif_channels->len;
    g_mutex_unlock (&self->notif_mutex);
    if (n_channels == 0)
      return -1;
  }

  /* (fetched here too when there is none or it is old: the refresh that
   * fetches it runs once a day) */
  meta = aur_meta_load (NULL);
  if (meta == NULL)
    {
      g_debug ("AUR search: no package list");
      return 0;
    }
  apps_only = aur_apps_only ();

  /* the AUR's packages already entries: those of the last refresh */
  known = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  if (g_file_get_contents (apps_path, &apps, NULL, NULL))
    {
      g_auto (GStrv) lines = g_strsplit (apps, "\n", -1);

      for (guint i = 0; lines[i] != NULL; i++)
        if (g_str_has_prefix (lines[i], BZ_PACMAN_UNIQUE_ID_SCOPE "::" BZ_PACMAN_AUR_REPO "::"))
          g_hash_table_add (known, g_strdup (lines[i] + strlen (BZ_PACMAN_UNIQUE_ID_SCOPE "::" BZ_PACMAN_AUR_REPO "::")));
    }

  matches  = g_array_new (FALSE, FALSE, sizeof (AurMatch));
  contents = g_mapped_file_get_contents (meta);
  end      = contents + g_mapped_file_get_length (meta);
  for (const char *line = contents; line < end;)
    {
      const char *nl  = memchr (line, '\n', end - line);
      gsize       len = nl != NULL ? (gsize) (nl - line) : (gsize) (end - line);

      if (line_matches (line, len, data->terms))
        {
          const char *tab = line + len;
          AurMatch    match;

          /* (the popularity is the last field) */
          while (tab > line && tab[-1] != '\t')
            tab--;
          match.line       = line;
          match.len        = len;
          match.rank       = aur_match_rank (line, len, data->terms);
          match.popularity = g_ascii_strtod (tab, NULL);
          g_array_append_val (matches, match);
        }
      line += len + 1;
    }
  g_array_sort (matches, aur_match_cmp);
  g_debug ("AUR search: %u matches, %u known already", matches->len, g_hash_table_size (known));

  entries = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < matches->len && entries->len < AUR_SEARCH_MAX; i++)
    {
      AurMatch        *match     = &g_array_index (matches, AurMatch, i);
      g_autofree char *copy      = g_strndup (match->line, match->len);
      g_auto (GStrv) fields      = g_strsplit (copy, "\t", META_LAST);
      g_autofree char *tokens    = NULL;
      BzEntry         *entry     = NULL;
      gboolean         new       = FALSE;

      if (g_strv_length (fields) < META_LAST || g_hash_table_contains (known, fields[META_NAME]))
        continue;
      /* (only apps, unless the user wants everything) */
      if (apps_only && g_strcmp0 (fields[META_GUI], "1") != 0)
        continue;

      g_mutex_lock (&self->search_mutex);
      new = !g_hash_table_contains (self->searched, fields[META_NAME]);
      if (new)
        g_hash_table_add (self->searched, g_strdup (fields[META_NAME]));
      g_mutex_unlock (&self->search_mutex);
      if (!new)
        continue;

      entry = make_entry (BZ_PACMAN_AUR_REPO, fields[META_NAME], fields[META_BASE], fields[META_VERSION],
                          NULL, fields[META_DESCRIPTION], fields[META_URL]);
      if (entry == NULL)
        continue;
      bz_pacman_entry_set_gui (BZ_PACMAN_ENTRY (entry), g_strcmp0 (fields[META_GUI], "1") == 0);
      tokens = g_strdup_printf ("%s %s", fields[META_NAME], fields[META_DESCRIPTION]);
      g_object_set (entry, "search-tokens", tokens, NULL);
      g_ptr_array_add (entries, entry);
    }

  if (entries->len > 0)
    {
      g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

      bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_TELL_INCOMING);
      bz_backend_notification_set_n_incoming (notif, entries->len);
      send_notif_all (self, notif);
    }
  for (guint i = 0; i < entries->len; i++)
    {
      g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

      bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REPLACE_ENTRY);
      bz_backend_notification_set_entry (notif, g_ptr_array_index (entries, i));
      send_notif_all (self, notif);
    }

  g_debug ("AUR search: %u entries sent", entries->len);
  return (int) entries->len;
}

/* The Snap Store's programs a search finds which are no entry yet, made
 * into entries and sent as the AUR's are (Snap Support on); each search
 * asked once. Resolves to how many were sent. */
static int
search_snaps_run (SearchData *data)
{
  BzPacmanInstance *self          = data->self;
  g_autofree char *query          = g_strjoinv (" ", data->terms);
  g_autofree char *apps_path      = app_ids_filename ();
  g_autofree char *apps           = NULL;
  g_autoptr (GHashTable) known    = NULL;
  g_autoptr (GError) local_error  = NULL;
  g_autoptr (GPtrArray) snaps     = NULL;
  g_autoptr (GPtrArray) entries   = NULL;
  gboolean asked                  = FALSE;

  if (!bz_snap_wanted ())
    return 0;
  g_mutex_lock (&self->search_mutex);
  asked = !g_hash_table_add (self->snap_queries, g_strdup (query));
  g_mutex_unlock (&self->search_mutex);
  if (asked)
    return 0;

  snaps = bz_snap_store_find ((const char *const *) data->terms, NULL, &local_error);
  if (snaps == NULL)
    {
      g_debug ("Snap Store search: %s", local_error->message);
      /* (asked again next time: it may have been the network) */
      g_mutex_lock (&self->search_mutex);
      g_hash_table_remove (self->snap_queries, query);
      g_mutex_unlock (&self->search_mutex);
      return 0;
    }

  /* the snaps already entries: the installed ones, of the last refresh */
  known = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  if (g_file_get_contents (apps_path, &apps, NULL, NULL))
    {
      g_auto (GStrv) lines = g_strsplit (apps, "\n", -1);

      for (guint i = 0; lines[i] != NULL; i++)
        if (g_str_has_prefix (lines[i], BZ_PACMAN_UNIQUE_ID_SCOPE "::" BZ_PACMAN_SNAP_REPO "::"))
          g_hash_table_add (known, g_strdup (lines[i] + strlen (BZ_PACMAN_UNIQUE_ID_SCOPE "::" BZ_PACMAN_SNAP_REPO "::")));
    }

  entries = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < snaps->len; i++)
    {
      const BzSnap    *snap  = g_ptr_array_index (snaps, i);
      g_autofree char *key   = g_strconcat ("snap::", snap->name, NULL);
      BzEntry         *entry = NULL;
      gboolean         new   = FALSE;

      if (g_hash_table_contains (known, snap->name))
        continue;
      g_mutex_lock (&self->search_mutex);
      new = g_hash_table_add (self->searched, g_strdup (key));
      g_mutex_unlock (&self->search_mutex);
      if (!new)
        continue;
      entry = snap_entry (snap);
      if (entry != NULL)
        g_ptr_array_add (entries, entry);
    }

  if (entries->len > 0)
    {
      g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

      bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_TELL_INCOMING);
      bz_backend_notification_set_n_incoming (notif, entries->len);
      send_notif_all (self, notif);
    }
  for (guint i = 0; i < entries->len; i++)
    {
      g_autoptr (BzBackendNotification) notif = bz_backend_notification_new ();

      bz_backend_notification_set_kind (notif, BZ_BACKEND_NOTIFICATION_KIND_REPLACE_ENTRY);
      bz_backend_notification_set_entry (notif, g_ptr_array_index (entries, i));
      send_notif_all (self, notif);
    }
  g_debug ("Snap Store search: %u found, %u entries sent", snaps->len, entries->len);
  return (int) entries->len;
}

/* The AUR's, then the Snap Store's (-1: nobody listening yet, ask again) */
static DexFuture *
search_aur_fiber (SearchData *data)
{
  int aur   = search_aur_run (data);
  int snaps = 0;

  if (aur < 0)
    return dex_future_new_for_int (aur);
  snaps = search_snaps_run (data);
  return dex_future_new_for_int (aur + snaps);
}

/* Makes the AUR's packages of no app the catalogues know which have every
 * one of @terms in their name or description into entries (up to 40, the
 * most popular first), and sends them. Resolves to how many it sent. */
DexFuture *
bz_pacman_instance_search_aur (BzPacmanInstance  *self,
                               const char *const *terms)
{
  g_autoptr (SearchData) data = NULL;
  g_autoptr (GStrvBuilder) down = g_strv_builder_new ();
  guint length = 0;

  dex_return_error_if_fail (BZ_IS_PACMAN_INSTANCE (self));

  for (guint i = 0; terms != NULL && terms[i] != NULL; i++)
    {
      if (*terms[i] == '\0')
        continue;
      g_strv_builder_take (down, g_ascii_strdown (terms[i], -1));
      length += strlen (terms[i]);
    }
  if (length < 2)
    return dex_future_new_for_int (0);

  data        = search_data_new ();
  data->self  = g_object_ref (self);
  data->terms = g_strv_builder_end (down);

  return dex_scheduler_spawn (self->scheduler, bz_get_dex_stack_size (),
                              (DexFiberFunc) search_aur_fiber,
                              search_data_ref (data), search_data_unref);
}

/* ------------------------------------------------------------------ */
/* the backend */

static DexChannel *
bz_pacman_instance_create_notification_channel (BzBackend *backend)
{
  BzPacmanInstance *self         = BZ_PACMAN_INSTANCE (backend);
  g_autoptr (DexChannel) channel = dex_channel_new (0);

  bz_pacman_instance_add_notification_channel (self, channel);
  return g_steal_pointer (&channel);
}

static DexFuture *
spawn_task (BzPacmanInstance *self,
            GCancellable     *cancellable,
            DexFiberFunc      func)
{
  g_autoptr (TaskData) data = task_data_new ();

  data->self        = g_object_ref (self);
  data->cancellable = bz_object_maybe_ref (cancellable);

  return dex_scheduler_spawn (self->scheduler, bz_get_dex_stack_size (),
                              func, task_data_ref (data), task_data_unref);
}

static DexFuture *
bz_pacman_instance_retrieve_remote_entries (BzBackend    *backend,
                                            GCancellable *cancellable)
{
  return spawn_task (BZ_PACMAN_INSTANCE (backend), cancellable, (DexFiberFunc) retrieve_entries_fiber);
}

static DexFuture *
bz_pacman_instance_retrieve_install_ids (BzBackend    *backend,
                                         GCancellable *cancellable)
{
  return spawn_task (BZ_PACMAN_INSTANCE (backend), cancellable, (DexFiberFunc) retrieve_install_ids_fiber);
}

static DexFuture *
bz_pacman_instance_retrieve_update_ids (BzBackend    *backend,
                                        GCancellable *cancellable)
{
  return spawn_task (BZ_PACMAN_INSTANCE (backend), cancellable, (DexFiberFunc) retrieve_update_ids_fiber);
}

static DexFuture *
bz_pacman_instance_list_repositories (BzBackend    *backend,
                                      GCancellable *cancellable)
{
  return spawn_task (BZ_PACMAN_INSTANCE (backend), cancellable, (DexFiberFunc) list_repositories_fiber);
}

static GPtrArray *
entries_dup (BzEntry **entries,
             guint     n_entries)
{
  GPtrArray *array = g_ptr_array_new_with_free_func (g_object_unref);

  for (guint i = 0; i < n_entries; i++)
    if (BZ_IS_PACMAN_ENTRY (entries[i]))
      g_ptr_array_add (array, g_object_ref (entries[i]));
  return array;
}

static DexFuture *
bz_pacman_instance_schedule_transaction (BzBackend    *backend,
                                         BzEntry     **installs,
                                         guint         n_installs,
                                         BzEntry     **updates,
                                         guint         n_updates,
                                         BzEntry     **removals,
                                         guint         n_removals,
                                         DexChannel   *channel,
                                         GCancellable *cancellable)
{
  BzPacmanInstance *self           = BZ_PACMAN_INSTANCE (backend);
  g_autoptr (TransactionData) data = transaction_data_new ();

  data->self        = g_object_ref (self);
  data->cancellable = bz_object_maybe_ref (cancellable);
  data->installs    = entries_dup (installs, n_installs);
  data->updates     = entries_dup (updates, n_updates);
  data->removals    = entries_dup (removals, n_removals);
  data->channel     = bz_dex_maybe_ref (channel);

  return dex_scheduler_spawn (self->scheduler, bz_get_dex_stack_size (),
                              (DexFiberFunc) transaction_fiber,
                              transaction_data_ref (data), transaction_data_unref);
}

static void
backend_iface_init (BzBackendInterface *iface)
{
  iface->create_notification_channel = bz_pacman_instance_create_notification_channel;
  iface->retrieve_remote_entries     = bz_pacman_instance_retrieve_remote_entries;
  iface->retrieve_install_ids        = bz_pacman_instance_retrieve_install_ids;
  iface->retrieve_update_ids         = bz_pacman_instance_retrieve_update_ids;
  iface->list_repositories           = bz_pacman_instance_list_repositories;
  iface->schedule_transaction        = bz_pacman_instance_schedule_transaction;
}

static void
bz_pacman_instance_dispose (GObject *object)
{
  BzPacmanInstance *self = BZ_PACMAN_INSTANCE (object);

  dex_clear (&self->scheduler);
  g_clear_pointer (&self->notif_channels, g_ptr_array_unref);
  g_mutex_clear (&self->notif_mutex);
  g_clear_pointer (&self->searched, g_hash_table_unref);
  g_clear_pointer (&self->snap_queries, g_hash_table_unref);
  g_mutex_clear (&self->search_mutex);
  g_clear_handle_id (&self->appimage_scan, g_source_remove);
  if (self->appimage_monitor != NULL)
    {
      g_signal_handlers_disconnect_by_data (self->appimage_monitor, self);
      g_file_monitor_cancel (self->appimage_monitor);
    }
  g_clear_object (&self->appimage_monitor);
  g_clear_pointer (&self->appimages, g_hash_table_unref);
  g_clear_handle_id (&self->desktop_scan, g_source_remove);
  desktop_monitors_clear (self);
  g_clear_pointer (&self->desktop_known, g_hash_table_unref);
  g_clear_pointer (&self->appimage_updates, g_hash_table_unref);
  g_clear_pointer (&self->appimage_checked, g_hash_table_unref);
  g_clear_pointer (&self->github_updates, g_hash_table_unref);
  g_clear_pointer (&self->github_checked, g_hash_table_unref);
  g_mutex_clear (&self->appimage_mutex);

  G_OBJECT_CLASS (bz_pacman_instance_parent_class)->dispose (object);
}

static void
bz_pacman_instance_class_init (BzPacmanInstanceClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = bz_pacman_instance_dispose;
}

static void
bz_pacman_instance_init (BzPacmanInstance *self)
{
  self->scheduler      = dex_thread_pool_scheduler_new ();
  self->notif_channels = g_ptr_array_new_with_free_func (dex_unref);
  g_mutex_init (&self->notif_mutex);
  self->searched = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->snap_queries = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_mutex_init (&self->search_mutex);

  self->appimages = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_mutex_init (&self->appimage_mutex);
  self->appimage_updates = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) bz_appimage_update_free);
  self->appimage_checked = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  self->github_updates   = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) bz_github_release_free);
  self->github_checked   = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  {
    g_autoptr (GPtrArray) files = list_appimages ();
    g_autofree char *dir        = bz_appimage_dir ();
    g_autoptr (GFile) apps      = g_file_new_for_path (dir);

    for (guint i = 0; i < files->len; i++)
      g_hash_table_add (self->appimages, g_strdup (g_ptr_array_index (files, i)));
    self->appimage_monitor = g_file_monitor_directory (apps, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    if (self->appimage_monitor != NULL)
      g_signal_connect (self->appimage_monitor, "changed", G_CALLBACK (appimages_changed), self);
  }
}

/* Whether this system's packages are pacman's, APT's, DNF's or Zypper's
 * (with pkexec to run it) */
gboolean
bz_pacman_instance_is_available (void)
{
  return package_manager () != PM_NONE;
}

gboolean
bz_pacman_instance_has_aur (void)
{
  return package_manager () == PM_PACMAN || bz_distrobox_aur_wanted ();
}

const char *
bz_pacman_instance_native_format (void)
{
  switch (package_manager ())
    {
    case PM_PACMAN:
      return "pacman";
    case PM_APT:
      return "apt";
    case PM_DNF:
      return "dnf";
    case PM_ZYPPER:
      return "zypper";
    case PM_NONE:
    default:
      return NULL;
    }
}

BzEntry *
bz_pacman_instance_github_entry_new (const BzGithubRelease *release,
                                     const BzGithubAsset   *asset,
                                     gboolean               prerelease,
                                     gboolean               game)
{
  g_autoptr (BzGithubApp) app = g_new0 (BzGithubApp, 1);
  BzEntry                *entry = NULL;

  app->owner       = g_strdup (release->owner);
  app->repo        = g_strdup (release->repo);
  app->kind        = asset->kind;
  app->prerelease  = prerelease;
  app->tag         = g_strdup (release->tag);
  app->description = g_strdup (release->description);
  app->html_url    = g_strdup (release->html_url);
  entry            = github_entry (app);
  if (entry == NULL)
    return NULL;
  g_object_set_data_full (G_OBJECT (entry), "flamingo-github-release", github_release_copy (release),
                          (GDestroyNotify) bz_github_release_free);
  g_object_set_data_full (G_OBJECT (entry), "flamingo-github-asset", g_strdup (asset->name), g_free);
  g_object_set_data (G_OBJECT (entry), "flamingo-github-prerelease", GINT_TO_POINTER (prerelease));
  g_object_set_data (G_OBJECT (entry), "flamingo-github-game", GINT_TO_POINTER (game));
  return entry;
}

BzPacmanInstance *
bz_pacman_instance_new (void)
{
  return g_object_new (BZ_TYPE_PACMAN_INSTANCE, NULL);
}

/* Sends what it tells on @channel too: BzMultiBackend's */
void
bz_pacman_instance_add_notification_channel (BzPacmanInstance *self,
                                             DexChannel       *channel)
{
  g_return_if_fail (BZ_IS_PACMAN_INSTANCE (self));

  g_mutex_lock (&self->notif_mutex);
  g_ptr_array_add (self->notif_channels, dex_ref (channel));
  g_mutex_unlock (&self->notif_mutex);
}

/* End of bz-pacman-instance.c */

/* The AUR's packages that are no app with a window, by name, from the
 * list's own mark (META_GUI): read again when the list changes, looked at
 * no more than once a minute. NULL when there is no list. */
GHashTable *
bz_pacman_aur_dup_non_apps (void)
{
  static GMutex      mutex;
  static GHashTable *set      = NULL;
  static gint64      checked  = 0;
  static gint64      loaded   = 0;
  GHashTable        *result   = NULL;
  gint64             now      = g_get_monotonic_time ();

  g_mutex_lock (&mutex);
  if (set == NULL || now - checked > 60 * (gint64) G_USEC_PER_SEC)
    {
      g_autofree char *filename = aur_meta_filename ();
      GStatBuf         st       = { 0 };

      checked = now;
      if (g_stat (filename, &st) == 0 && st.st_mtime != loaded)
        {
          g_autoptr (GMappedFile) meta = g_mapped_file_new (filename, FALSE, NULL);

          if (meta != NULL)
            {
              const char *contents = g_mapped_file_get_contents (meta);
              const char *end      = contents + g_mapped_file_get_length (meta);
              GHashTable *fresh    = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
              g_autoptr (GHashTable) apps = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

              for (const char *line = contents; line < end;)
                {
                  const char *nl  = memchr (line, '\n', end - line);
                  gsize       len = nl != NULL ? (gsize) (nl - line) : (gsize) (end - line);
                  const char *tab = memchr (line, '\t', len);
                  const char *gui = line;

                  /* the mark is the field before the last */
                  for (int f = 0; f < META_GUI && gui != NULL; f++)
                    {
                      gui = memchr (gui, '\t', line + len - gui);
                      if (gui != NULL)
                        gui++;
                    }
                  /* (by the ID the variants share: hidden when none is an app) */
                  if (tab != NULL && gui != NULL)
                    {
                      g_autofree char *name = g_strndup (line, tab - line);

                      g_hash_table_add (*gui == '1' ? apps : fresh, bz_pacman_strip_variant (name));
                    }
                  line += len + 1;
                }
              {
                GHashTableIter iter;
                gpointer       key = NULL;

                g_hash_table_iter_init (&iter, apps);
                while (g_hash_table_iter_next (&iter, &key, NULL))
                  g_hash_table_remove (fresh, key);
              }
              g_clear_pointer (&set, g_hash_table_unref);
              set    = fresh;
              loaded = st.st_mtime;
            }
        }
    }
  if (set != NULL)
    result = g_hash_table_ref (set);
  g_mutex_unlock (&mutex);
  return result;
}
