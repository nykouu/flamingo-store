/* bz-distrobox.c
 *
 * Flamingo Store's containers: another Linux system's packages installed in
 * a Distrobox container, its apps put in the host's menu. The AUR's on a
 * system that is not Arch Linux (built in an Arch container, each build
 * script reviewed first as on Arch), and a release's .deb or .rpm on one
 * whose packages are other (in a Debian or Fedora container). One
 * container a system, made the first time it is needed and kept: its
 * packages share it, as an AUR helper's share the system.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "FLAMINGO::DISTROBOX"

#include "config.h"

#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <string.h>

#include "bz-distrobox.h"

static const struct
{
  const char *name;
  const char *label;
  const char *image;
  /* what the container needs past its image, run in it (as root) once */
  const char *const setup[12];
} boxes[] = {
  [BZ_BOX_NONE]   = { NULL, NULL, NULL, { NULL } },
  /* (base-devel and git: makepkg's, for the AUR's build scripts) */
  [BZ_BOX_ARCH]   = { "flamingo-arch", N_ ("Arch Linux"), "docker.io/library/archlinux:latest",
                      { "pacman", "-Syu", "--noconfirm", "--needed", "base-devel", "git", NULL } },
  [BZ_BOX_DEBIAN] = { "flamingo-debian", N_ ("Debian"), "docker.io/library/debian:stable",
                      { "apt-get", "update", NULL } },
  [BZ_BOX_FEDORA] = { "flamingo-fedora", N_ ("Fedora"), "registry.fedoraproject.org/fedora:latest",
                      { "dnf", "--assumeyes", "makecache", NULL } },
};

/* Runs @argv, its output (and its errors) in @out; blocks */
static gboolean
box_run_argv (const char *const *argv,
     char             **out,
     GCancellable      *cancellable,
     GError           **error)
{
  g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                                        G_SUBPROCESS_FLAGS_STDERR_MERGE);
  g_autoptr (GSubprocess) proc             = NULL;
  g_autofree char *output                  = NULL;

  g_subprocess_launcher_setenv (launcher, "LC_ALL", "C.UTF-8", TRUE);
  proc = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (proc == NULL)
    return FALSE;
  if (!g_subprocess_communicate_utf8 (proc, NULL, cancellable, &output, NULL, error))
    return FALSE;
  if (!g_subprocess_get_successful (proc))
    {
      gsize len = output != NULL ? strlen (output) : 0;

      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s failed: %s", argv[0],
                   g_strstrip (output != NULL ? output + (len > 1200 ? len - 1200 : 0) : (char *) ""));
      return FALSE;
    }
  if (out != NULL)
    *out = g_steal_pointer (&output);
  return TRUE;
}

gboolean
bz_distrobox_available (void)
{
  g_autofree char *distrobox = g_find_program_in_path ("distrobox");
  g_autofree char *podman    = g_find_program_in_path ("podman");
  g_autofree char *docker    = g_find_program_in_path ("docker");

  return distrobox != NULL && (podman != NULL || docker != NULL);
}

const char *
bz_distrobox_name (BzBox box)
{
  return box > BZ_BOX_NONE && box <= BZ_BOX_FEDORA ? boxes[box].name : NULL;
}

const char *
bz_distrobox_label (BzBox box)
{
  return box > BZ_BOX_NONE && box <= BZ_BOX_FEDORA ? _ (boxes[box].label) : NULL;
}

BzBox
bz_distrobox_from_name (const char *name)
{
  for (BzBox box = BZ_BOX_ARCH; box <= BZ_BOX_FEDORA; box++)
    if (g_strcmp0 (name, boxes[box].name) == 0)
      return box;
  return BZ_BOX_NONE;
}

BzBox
bz_distrobox_for_file (const char *name)
{
  g_autofree char *lower = g_ascii_strdown (name != NULL ? name : "", -1);

  if (g_str_has_suffix (lower, ".pkg.tar.zst") || g_str_has_suffix (lower, ".pkg.tar.xz"))
    return BZ_BOX_ARCH;
  if (g_str_has_suffix (lower, ".deb"))
    return BZ_BOX_DEBIAN;
  if (g_str_has_suffix (lower, ".rpm"))
    return BZ_BOX_FEDORA;
  return BZ_BOX_NONE;
}

gboolean
bz_distrobox_aur_wanted (void)
{
  g_autoptr (GSettings) settings = NULL;
  g_autofree char *pacman        = g_find_program_in_path ("pacman");
  GSettingsSchemaSource *source  = g_settings_schema_source_get_default ();
  g_autoptr (GSettingsSchema) schema = source != NULL ? g_settings_schema_source_lookup (source, APPLICATION_ID, TRUE) : NULL;

  /* (Arch's own AUR is the system's: no container) */
  if (pacman != NULL || schema == NULL || !g_settings_schema_has_key (schema, "aur-in-distrobox"))
    return FALSE;
  settings = g_settings_new (APPLICATION_ID);
  return g_settings_get_boolean (settings, "aur-in-distrobox") && bz_distrobox_available ();
}

static char *
box_stamp_path (BzBox box)
{
  return g_strdup_printf ("%s/flamingo-store/distrobox/%s.ready", g_get_user_data_dir (), boxes[box].name);
}

/* Whether Distrobox has the container (made, whether or not it runs) */
static gboolean
box_exists (BzBox         box,
        GCancellable *cancellable)
{
  const char *argv[]       = { "distrobox", "list", "--no-color", NULL };
  g_autofree char *out     = NULL;
  g_auto (GStrv) lines     = NULL;

  if (!box_run_argv (argv, &out, cancellable, NULL))
    return FALSE;
  lines = g_strsplit (out, "\n", -1);
  /* (ID | NAME | STATUS | IMAGE) */
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) cols = g_strsplit (lines[i], "|", -1);

      if (g_strv_length (cols) >= 2 && g_strcmp0 (g_strstrip (cols[1]), boxes[box].name) == 0)
        return TRUE;
    }
  return FALSE;
}

gboolean
bz_distrobox_is_ready (BzBox box)
{
  g_autofree char *stamp = NULL;

  if (box <= BZ_BOX_NONE || box > BZ_BOX_FEDORA)
    return FALSE;
  stamp = box_stamp_path (box);
  return g_file_test (stamp, G_FILE_TEST_EXISTS);
}

GPtrArray *
bz_distrobox_argv (BzBox              box,
                   const char *const *argv)
{
  GPtrArray *out = g_ptr_array_new_with_free_func (g_free);
  guint      i   = 0;

  g_ptr_array_add (out, g_strdup ("distrobox"));
  g_ptr_array_add (out, g_strdup ("enter"));
  /* (no terminal: its output is read) */
  g_ptr_array_add (out, g_strdup ("--no-tty"));
  g_ptr_array_add (out, g_strdup (boxes[box].name));
  g_ptr_array_add (out, g_strdup ("--"));
  if (argv[0] != NULL && g_strcmp0 (argv[0], "pkexec") == 0)
    {
      g_ptr_array_add (out, g_strdup ("sudo"));
      i = 1;
    }
  for (; argv[i] != NULL; i++)
    g_ptr_array_add (out, g_strdup (argv[i]));
  g_ptr_array_add (out, NULL);
  return out;
}

gboolean
bz_distrobox_run (BzBox              box,
                  const char *const *argv,
                  char             **out,
                  GCancellable      *cancellable,
                  GError           **error)
{
  g_autoptr (GPtrArray) wrapped = bz_distrobox_argv (box, argv);

  return box_run_argv ((const char *const *) wrapped->pdata, out, cancellable, error);
}

gboolean
bz_distrobox_ensure (BzBox              box,
                     BzDistroboxStatus  status,
                     gpointer           user_data,
                     GCancellable      *cancellable,
                     GError           **error)
{
  g_autofree char *stamp = NULL;
  g_autofree char *dir   = NULL;

  if (box <= BZ_BOX_NONE || box > BZ_BOX_FEDORA)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, _ ("No container is made for this"));
      return FALSE;
    }
  if (!bz_distrobox_available ())
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                   _ ("Installing other systems’ packages needs Distrobox, and Podman or Docker"));
      return FALSE;
    }
  stamp = box_stamp_path (box);
  if (g_file_test (stamp, G_FILE_TEST_EXISTS) && box_exists (box, cancellable))
    return TRUE;

  if (!box_exists (box, cancellable))
    {
      /* (--no-entry: no menu entry of its own for the container) */
      const char *create[] = { "distrobox", "create", "--yes", "--no-entry", "--name", boxes[box].name,
                               "--image", boxes[box].image, NULL };

      if (status != NULL)
        {
          g_autofree char *s = g_strdup_printf (_ ("Making the %s container"), _ (boxes[box].label));

          status (s, user_data);
        }
      if (!box_run_argv (create, NULL, cancellable, error))
        return FALSE;
    }

  /* (its first start sets it up: the longest part, done once) */
  if (status != NULL)
    {
      g_autofree char *s = g_strdup_printf (_ ("Setting up the %s container"), _ (boxes[box].label));

      status (s, user_data);
    }
  {
    const char *const nothing[] = { "true", NULL };

    if (!bz_distrobox_run (box, nothing, NULL, cancellable, error))
      return FALSE;
  }
  if (boxes[box].setup[0] != NULL)
    {
      g_autoptr (GPtrArray) argv = g_ptr_array_new ();

      g_ptr_array_add (argv, (gpointer) "pkexec");
      for (guint i = 0; boxes[box].setup[i] != NULL; i++)
        g_ptr_array_add (argv, (gpointer) boxes[box].setup[i]);
      g_ptr_array_add (argv, NULL);
      if (!bz_distrobox_run (box, (const char *const *) argv->pdata, NULL, cancellable, error))
        return FALSE;
    }

  dir = g_path_get_dirname (stamp);
  g_mkdir_with_parents (dir, 0755);
  g_file_set_contents (stamp, "", 0, NULL);
  return TRUE;
}

char *
bz_distrobox_package_name (BzBox        box,
                           const char  *file,
                           GError     **error)
{
  const char *arch[]   = { "pacman", "-Qqp", file, NULL };
  const char *debian[] = { "dpkg-deb", "--field", file, "Package", NULL };
  const char *fedora[] = { "rpm", "--query", "--package", "--queryformat", "%{NAME}", file, NULL };
  g_autofree char *out = NULL;

  if (!bz_distrobox_run (box, box == BZ_BOX_ARCH ? arch : box == BZ_BOX_DEBIAN ? debian : fedora, &out, NULL, error))
    return NULL;
  g_strstrip (out);
  /* (the last line: the container may say something first) */
  {
    char *nl = strrchr (out, '\n');

    return g_strdup (nl != NULL ? nl + 1 : out);
  }
}

/* The .desktop files of the apps an installed package has, in the
 * container */
static GPtrArray *
box_package_apps (BzBox       box,
              const char *package)
{
  const char *arch[]       = { "pacman", "-Qlq", package, NULL };
  const char *debian[]     = { "dpkg", "--listfiles", package, NULL };
  const char *fedora[]     = { "rpm", "--query", "--list", package, NULL };
  g_autofree char *out     = NULL;
  g_auto (GStrv) lines     = NULL;
  GPtrArray       *apps    = g_ptr_array_new_with_free_func (g_free);

  if (!bz_distrobox_run (box, box == BZ_BOX_ARCH ? arch : box == BZ_BOX_DEBIAN ? debian : fedora, &out, NULL, NULL))
    return apps;
  lines = g_strsplit (out, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      const char *l = g_strstrip (lines[i]);

      if (g_str_has_prefix (l, "/usr/share/applications/") && g_str_has_suffix (l, ".desktop") &&
          strchr (l + strlen ("/usr/share/applications/"), '/') == NULL)
        g_ptr_array_add (apps, g_strdup (l));
    }
  return apps;
}

GPtrArray *
bz_distrobox_export_apps (BzBox        box,
                          const char  *package,
                          GError     **error)
{
  g_autoptr (GPtrArray) apps = box_package_apps (box, package);
  GPtrArray *made            = g_ptr_array_new_with_free_func (g_free);

  for (guint i = 0; i < apps->len; i++)
    {
      const char      *app   = g_ptr_array_index (apps, i);
      const char      *argv[] = { "distrobox-export", "--app", app, NULL };
      g_autofree char *base  = g_path_get_basename (app);
      g_autofree char *named = g_strdup_printf ("%s-%s", boxes[box].name, base);
      g_autofree char *host  = g_build_filename (g_get_user_data_dir (), "applications", named, NULL);
      g_autoptr (GError) local_error = NULL;

      if (!bz_distrobox_run (box, argv, NULL, NULL, &local_error))
        {
          g_warning ("distrobox-export %s: %s", app, local_error->message);
          continue;
        }
      if (g_file_test (host, G_FILE_TEST_EXISTS))
        g_ptr_array_add (made, g_steal_pointer (&host));
    }
  if (apps->len > 0 && made->len == 0)
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("Its apps could not be added to the menu"));
  return made;
}

void
bz_distrobox_unexport_apps (BzBox       box,
                            const char *package)
{
  g_autoptr (GPtrArray) apps = box_package_apps (box, package);

  for (guint i = 0; i < apps->len; i++)
    {
      const char *argv[] = { "distrobox-export", "--app", g_ptr_array_index (apps, i), "--delete", NULL };

      bz_distrobox_run (box, argv, NULL, NULL, NULL);
    }
}

GHashTable *
bz_distrobox_foreign_packages (BzBox         box,
                               GCancellable *cancellable)
{
  GHashTable      *result = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  const char      *argv[] = { "pacman", "-Qm", NULL };
  g_autofree char *out    = NULL;
  g_auto (GStrv) lines    = NULL;

  /* (only Arch's: the AUR's packages; not run when it was never made) */
  if (box != BZ_BOX_ARCH || !bz_distrobox_is_ready (box) ||
      !bz_distrobox_run (box, argv, &out, cancellable, NULL))
    return result;
  lines = g_strsplit (out, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) parts = g_strsplit (g_strstrip (lines[i]), " ", 2);

      if (g_strv_length (parts) == 2 && *parts[0] != '\0')
        g_hash_table_replace (result, g_strdup (parts[0]), g_strdup (parts[1]));
    }
  return result;
}
