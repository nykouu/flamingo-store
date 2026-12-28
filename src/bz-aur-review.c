/* bz-aur-review.c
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

/* The review of a package's build files before it is built from the AUR.
 *
 * The AUR's packages are build scripts its users upload: nobody checks
 * them, makepkg runs them with the user's rights and pacman installs what
 * they make as root. So nothing is built before the user has seen what
 * will run. The dialog downloads the package's snapshot (the files of its
 * git repository) into the cache, shows every file and what the package
 * needs, and the backend builds those same files: the folder it was shown,
 * with the PKGBUILD it was shown (checked by its SHA-256).
 *
 * What the package needs comes from its .SRCINFO, the summary its
 * maintainer uploads with the PKGBUILD. Working it out from the PKGBUILD
 * itself would mean running it before it was read. makepkg checks the real
 * dependencies when it builds, so a wrong .SRCINFO stops the build there. */

#define G_LOG_DOMAIN "FLAMINGO-STORE::AUR-REVIEW"

#include "config.h"

#include <adwaita.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <gtksourceview/gtksource.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <libsoup/soup.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>

#include "bz-distrobox.h"
#include "bz-aur-review.h"

#define AUR_SNAPSHOT     "https://aur.archlinux.org/cgit/aur.git/snapshot/%s.tar.gz"
#define AUR_PACKAGE_PAGE "https://aur.archlinux.org/packages/%s"
#define MAX_FILES        200
#define MAX_FILE_SIZE    (1024 * 1024)
#define KEEP_DOWNLOADS   (2 * 24 * 60 * 60)

/* ------------------------------------------------------------------ */
/* reviews the user accepted, until the backend takes them */

typedef struct
{
  char  *dir;
  char **repo_deps;
  char **replaces;
  char **aur_dirs;
  char **aur_shas;
  char  *sha256;
} Review;

static void
review_free (Review *review)
{
  g_free (review->dir);
  g_strfreev (review->repo_deps);
  g_strfreev (review->replaces);
  g_strfreev (review->aur_dirs);
  g_strfreev (review->aur_shas);
  g_free (review->sha256);
  g_free (review);
}

static GMutex      reviews_mutex;
static GHashTable *reviews = NULL;

static void
review_put (const char *unique_id,
            Review     *review)
{
  g_mutex_lock (&reviews_mutex);
  if (reviews == NULL)
    reviews = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) review_free);
  g_hash_table_replace (reviews, g_strdup (unique_id), review);
  g_mutex_unlock (&reviews_mutex);
}

gboolean
bz_aur_review_take (const char *unique_id,
                    char      **out_dir,
                    char     ***out_repo_deps,
                    char     ***out_replaces,
                    char     ***out_aur_dirs,
                    char     ***out_aur_shas,
                    char      **out_pkgbuild_sha256)
{
  Review *review = NULL;

  g_return_val_if_fail (unique_id != NULL, FALSE);

  g_mutex_lock (&reviews_mutex);
  if (reviews != NULL)
    {
      gpointer key = NULL;

      if (g_hash_table_steal_extended (reviews, unique_id, &key, (gpointer *) &review))
        g_free (key);
    }
  g_mutex_unlock (&reviews_mutex);

  if (review == NULL)
    return FALSE;

  if (out_dir != NULL)
    *out_dir = g_steal_pointer (&review->dir);
  if (out_repo_deps != NULL)
    *out_repo_deps = g_steal_pointer (&review->repo_deps);
  if (out_replaces != NULL)
    *out_replaces = g_steal_pointer (&review->replaces);
  if (out_aur_dirs != NULL)
    *out_aur_dirs = g_steal_pointer (&review->aur_dirs);
  if (out_aur_shas != NULL)
    *out_aur_shas = g_steal_pointer (&review->aur_shas);
  if (out_pkgbuild_sha256 != NULL)
    *out_pkgbuild_sha256 = g_steal_pointer (&review->sha256);
  review_free (review);
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* what the review shows, made in a thread */

typedef struct
{
  char    *name;   /* without its version: "glibc" */
  char    *spec;   /* as written: "glibc>=2.40" */
  char    *repo;   /* the repository it would come from, when not installed */
  char    *aur;    /* else the AUR's package base that has it, built first */
  gboolean installed;
} Dep;

static void
dep_free (Dep *dep)
{
  g_free (dep->name);
  g_free (dep->spec);
  g_free (dep->repo);
  g_free (dep->aur);
  g_free (dep);
}

typedef struct
{
  char      *dir;      /* the folder holding the PKGBUILD */
  GPtrArray *files;    /* names shown, the PKGBUILD first; "base/name" for a dependency's */
  GPtrArray *paths;    /* the files' paths, one for each name */
  GPtrArray *aur_dirs; /* the AUR dependencies' folders, in the order they are built */
  GPtrArray *aur_shas; /* the SHA-256 of each one's PKGBUILD */
  GPtrArray *deps;     /* of Dep */
  GPtrArray *replaces; /* the installed packages it conflicts with, removed by installing it */
  char      *sha256;   /* of the PKGBUILD */
  char      *blocker;  /* why it cannot be built here, when it cannot */
} Prepared;

static void
prepared_free (Prepared *prepared)
{
  g_free (prepared->dir);
  g_clear_pointer (&prepared->files, g_ptr_array_unref);
  g_clear_pointer (&prepared->paths, g_ptr_array_unref);
  g_clear_pointer (&prepared->aur_dirs, g_ptr_array_unref);
  g_clear_pointer (&prepared->aur_shas, g_ptr_array_unref);
  g_clear_pointer (&prepared->deps, g_ptr_array_unref);
  g_clear_pointer (&prepared->replaces, g_ptr_array_unref);
  g_free (prepared->sha256);
  g_free (prepared->blocker);
  g_free (prepared);
}

/* Runs @argv in @cwd; its output in @out_output whether it succeeded or
 * not, and its exit status in @out_status. FALSE only when it could not
 * run. */
static gboolean
capture (const char *const *argv,
         const char        *cwd,
         char             **out_output,
         int               *out_status,
         GCancellable      *cancellable,
         GError           **error)
{
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GSubprocess) subprocess       = NULL;

  g_autoptr (GPtrArray) boxed              = NULL;

  /* (on a system that is not Arch Linux, the AUR's packages are built and
   * installed in an Arch container: its pacman is asked, bz-distrobox.c) */
  if (g_strcmp0 (argv[0], "pacman") == 0 && bz_distrobox_aur_wanted ())
    {
      boxed = bz_distrobox_argv (BZ_BOX_ARCH, argv);
      argv  = (const char *const *) boxed->pdata;
    }
  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                        G_SUBPROCESS_FLAGS_STDERR_MERGE);
  g_subprocess_launcher_setenv (launcher, "LC_ALL", "C.UTF-8", TRUE);
  if (cwd != NULL)
    g_subprocess_launcher_set_cwd (launcher, cwd);
  subprocess = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (subprocess == NULL)
    return FALSE;
  if (!g_subprocess_communicate_utf8 (subprocess, NULL, cancellable, out_output, NULL, error))
    return FALSE;
  if (out_status != NULL)
    *out_status = g_subprocess_get_exit_status (subprocess);
  return TRUE;
}

/* Removes @file and what it holds. Only used on the cache's own folder. */
static void
remove_tree (GFile *file)
{
  g_autoptr (GFileEnumerator) children = NULL;

  children = g_file_enumerate_children (file, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
  if (children != NULL)
    {
      GFileInfo *info  = NULL;
      GFile     *child = NULL;

      while (g_file_enumerator_iterate (children, &info, &child, NULL, NULL) && info != NULL)
        {
          if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
            remove_tree (child);
          else
            g_file_delete (child, NULL, NULL);
        }
    }
  g_file_delete (file, NULL, NULL);
}

/* The build folders of earlier reviews, once a build has had time to use
 * them */
static void
prune_downloads (const char *root)
{
  g_autoptr (GDir) dir = NULL;
  const char      *name = NULL;
  gint64           now  = g_get_real_time () / G_USEC_PER_SEC;

  dir = g_dir_open (root, 0, NULL);
  if (dir == NULL)
    return;
  while ((name = g_dir_read_name (dir)) != NULL)
    {
      g_autofree char *path = g_build_filename (root, name, NULL);
      GStatBuf         st   = { 0 };

      if (g_lstat (path, &st) == 0 && now - st.st_mtime > KEEP_DOWNLOADS)
        {
          g_autoptr (GFile) file = g_file_new_for_path (path);

          remove_tree (file);
        }
    }
}

static gboolean
download (const char   *uri,
          const char   *filename,
          GCancellable *cancellable,
          GError      **error)
{
  g_autoptr (SoupSession) session    = NULL;
  g_autoptr (SoupMessage) message    = NULL;
  g_autoptr (GInputStream) body      = NULL;
  g_autoptr (GFile) file             = NULL;
  g_autoptr (GFileOutputStream) out  = NULL;

  session = soup_session_new ();
  soup_session_set_user_agent (session, "Flamingo-Store");
  message = soup_message_new (SOUP_METHOD_GET, uri);
  if (message == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Not an address: %s", uri);
      return FALSE;
    }
  body = soup_session_send (session, message, cancellable, error);
  if (body == NULL)
    return FALSE;
  if (soup_message_get_status (message) != SOUP_STATUS_OK)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("The AUR answered %u %s"),
                   soup_message_get_status (message),
                   soup_message_get_reason_phrase (message));
      return FALSE;
    }

  file = g_file_new_for_path (filename);
  out  = g_file_replace (file, NULL, FALSE, G_FILE_CREATE_PRIVATE, cancellable, error);
  if (out == NULL)
    return FALSE;
  return g_output_stream_splice (G_OUTPUT_STREAM (out), body,
                                 G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
                                     G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                 cancellable, error) >= 0;
}

/* a package base is letters, digits and @._+- (the AUR's own rule) */
static gboolean
is_valid_base (const char *base)
{
  if (base == NULL || *base == '\0' || *base == '.' || *base == '-')
    return FALSE;
  for (const char *p = base; *p != '\0'; p++)
    if (!g_ascii_isalnum (*p) && strchr ("@._+-", *p) == NULL)
      return FALSE;
  return TRUE;
}

/* the files under @dir, a few levels down: names relative to it */
static void
list_files (const char *root,
            const char *relative,
            guint       depth,
            GPtrArray  *out)
{
  g_autofree char *path = relative != NULL ? g_build_filename (root, relative, NULL) : g_strdup (root);
  g_autoptr (GDir) dir  = NULL;
  const char *name      = NULL;

  dir = g_dir_open (path, 0, NULL);
  if (dir == NULL)
    return;
  while ((name = g_dir_read_name (dir)) != NULL && out->len < MAX_FILES)
    {
      g_autofree char *child_rel  = relative != NULL ? g_build_filename (relative, name, NULL) : g_strdup (name);
      g_autofree char *child_path = g_build_filename (root, child_rel, NULL);
      GStatBuf         st         = { 0 };

      /* (git's own files and the generated summary) */
      if (g_strcmp0 (name, ".git") == 0 || g_strcmp0 (name, ".gitignore") == 0 ||
          g_strcmp0 (name, ".SRCINFO") == 0)
        continue;
      if (g_lstat (child_path, &st) != 0)
        continue;
      if (S_ISDIR (st.st_mode))
        {
          if (depth < 3)
            list_files (root, child_rel, depth + 1, out);
        }
      else
        g_ptr_array_add (out, g_steal_pointer (&child_rel));
    }
}

static int
file_order (gconstpointer a,
            gconstpointer b)
{
  const char *fa = *(const char *const *) a;
  const char *fb = *(const char *const *) b;
  int         ra = g_strcmp0 (fa, "PKGBUILD") == 0 ? 0 : g_str_has_suffix (fa, ".install") ? 1 : 2;
  int         rb = g_strcmp0 (fb, "PKGBUILD") == 0 ? 0 : g_str_has_suffix (fb, ".install") ? 1 : 2;

  if (ra != rb)
    return ra - rb;
  return g_strcmp0 (fa, fb);
}

/* What every package of the base needs to be built and run, from its
 * .SRCINFO: makepkg checks them all, the base's and each split package's */
static GPtrArray *
read_srcinfo_deps (const char *dir)
{
  g_autofree char *path     = g_build_filename (dir, ".SRCINFO", NULL);
  g_autofree char *contents = NULL;
  g_auto (GStrv) lines      = NULL;
  g_autoptr (GHashTable) seen = NULL;
  struct utsname   uts      = { 0 };
  const char      *keys[]   = { "depends", "makedepends", "checkdepends" };
  GPtrArray       *deps     = g_ptr_array_new_with_free_func ((GDestroyNotify) dep_free);

  if (!g_file_get_contents (path, &contents, NULL, NULL))
    return deps;
  uname (&uts);
  seen  = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  lines = g_strsplit (contents, "\n", -1);

  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) kv = g_strsplit (g_strstrip (lines[i]), " = ", 2);
      gboolean wanted   = FALSE;

      if (kv[0] == NULL || kv[1] == NULL || *kv[1] == '\0')
        continue;
      for (guint k = 0; k < G_N_ELEMENTS (keys); k++)
        {
          g_autofree char *arch_key = g_strdup_printf ("%s_%s", keys[k], uts.machine);

          if (g_strcmp0 (kv[0], keys[k]) == 0 || g_strcmp0 (kv[0], arch_key) == 0)
            wanted = TRUE;
        }
      if (!wanted || g_hash_table_contains (seen, kv[1]))
        continue;

      {
        Dep  *dep = g_new0 (Dep, 1);
        gsize len = strcspn (kv[1], "<>=");

        dep->spec = g_strdup (kv[1]);
        dep->name = g_strndup (kv[1], len);
        g_hash_table_add (seen, g_strdup (kv[1]));
        g_ptr_array_add (deps, dep);
      }
    }
  return deps;
}

/* The installed packages the base's packages conflict with, which pacman
 * removes to install them (vscodium for vscodium-bin): by name or by what
 * an installed package provides, from pacman's local database. Never the
 * base's own packages (an update replaces them anyway). */
static GPtrArray *
read_srcinfo_replaces (const char *dir)
{
  g_autofree char *path       = g_build_filename (dir, ".SRCINFO", NULL);
  g_autofree char *contents   = NULL;
  g_auto (GStrv) lines        = NULL;
  g_autoptr (GHashTable) own  = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GPtrArray) wants = g_ptr_array_new_with_free_func (g_free);
  g_autoptr (GHashTable) owner = NULL;   /* a name or a provision: the installed package */
  g_autoptr (GDir) local      = NULL;
  g_autoptr (GHashTable) seen = g_hash_table_new (g_str_hash, g_str_equal);
  struct utsname   uts        = { 0 };
  GPtrArray       *replaces   = g_ptr_array_new_with_free_func (g_free);
  const char      *name       = NULL;

  if (!g_file_get_contents (path, &contents, NULL, NULL))
    return replaces;
  uname (&uts);
  lines = g_strsplit (contents, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      g_auto (GStrv) kv = g_strsplit (g_strstrip (lines[i]), " = ", 2);
      g_autofree char *arch_key = g_strdup_printf ("conflicts_%s", uts.machine);

      if (kv[0] == NULL || kv[1] == NULL || *kv[1] == '\0')
        continue;
      if (g_strcmp0 (kv[0], "pkgname") == 0)
        g_hash_table_add (own, g_strdup (kv[1]));
      else if (g_strcmp0 (kv[0], "conflicts") == 0 || g_strcmp0 (kv[0], arch_key) == 0)
        g_ptr_array_add (wants, g_strndup (kv[1], strcspn (kv[1], "<>=")));
    }
  if (wants->len == 0)
    return replaces;

  owner = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  /* (in the Arch container: its packages, as pacman -Qi says them) */
  if (bz_distrobox_aur_wanted ())
    {
      const char *const qi[] = { "pacman", "-Qi", NULL };
      g_autofree char *out   = NULL;
      g_auto (GStrv) qlines  = NULL;
      g_autofree char *pkg   = NULL;

      if (capture (qi, NULL, &out, NULL, NULL, NULL) && out != NULL)
        {
          qlines = g_strsplit (out, "\n", -1);
          for (guint i = 0; qlines[i] != NULL; i++)
            {
              char *colon = strchr (qlines[i], ':');
              g_autofree char *key = colon != NULL ? g_strstrip (g_strndup (qlines[i], colon - qlines[i])) : NULL;
              const char *value    = colon != NULL ? colon + 1 : NULL;

              if (key == NULL)
                continue;
              if (g_strcmp0 (key, "Name") == 0)
                {
                  g_free (pkg);
                  pkg = g_strstrip (g_strdup (value));
                  g_hash_table_replace (owner, g_strdup (pkg), g_strdup (pkg));
                }
              else if (g_strcmp0 (key, "Provides") == 0 && pkg != NULL)
                {
                  g_auto (GStrv) provides = g_strsplit (g_strstrip ((char *) value), " ", -1);

                  for (guint j = 0; provides[j] != NULL; j++)
                    if (*provides[j] != '\0' && g_strcmp0 (provides[j], "None") != 0)
                      g_hash_table_insert (owner, g_strndup (provides[j], strcspn (provides[j], "<>=")), g_strdup (pkg));
                }
            }
        }
    }
  else
    local = g_dir_open ("/var/lib/pacman/local", 0, NULL);
  while (local != NULL && (name = g_dir_read_name (local)) != NULL)
    {
      g_autofree char *desc  = g_build_filename ("/var/lib/pacman/local", name, "desc", NULL);
      g_autofree char *text  = NULL;
      g_auto (GStrv) dlines  = NULL;
      const char      *pkg   = NULL;
      const char      *field = NULL;

      if (!g_file_get_contents (desc, &text, NULL, NULL))
        continue;
      dlines = g_strsplit (text, "\n", -1);
      for (guint i = 0; dlines[i] != NULL; i++)
        {
          if (dlines[i][0] == '%')
            field = dlines[i];
          else if (dlines[i][0] == '\0')
            field = NULL;
          else if (g_strcmp0 (field, "%NAME%") == 0)
            {
              pkg = dlines[i];
              g_hash_table_replace (owner, g_strdup (pkg), g_strdup (pkg));
            }
          else if (g_strcmp0 (field, "%PROVIDES%") == 0 && pkg != NULL)
            g_hash_table_insert (owner, g_strndup (dlines[i], strcspn (dlines[i], "<>=")), g_strdup (pkg));
        }
    }

  for (guint i = 0; i < wants->len; i++)
    {
      const char *pkg = g_hash_table_lookup (owner, g_ptr_array_index (wants, i));

      if (pkg != NULL && !g_hash_table_contains (own, pkg) && !g_hash_table_contains (seen, pkg))
        {
          g_hash_table_add (seen, (gpointer) pkg);
          g_ptr_array_add (replaces, g_strdup (pkg));
        }
    }
  return replaces;
}

/* Which of @deps are installed, and where pacman would take the others
 * from */
static void
resolve_deps (GPtrArray    *deps,
              GCancellable *cancellable)
{
  g_autoptr (GPtrArray) argv    = NULL;
  g_autoptr (GHashTable) needed = NULL;
  g_autofree char *output       = NULL;
  int              status       = 0;

  if (deps->len == 0)
    return;

  /* pacman -T prints those not satisfied */
  argv = g_ptr_array_new ();
  g_ptr_array_add (argv, (gpointer) "pacman");
  g_ptr_array_add (argv, (gpointer) "-T");
  for (guint i = 0; i < deps->len; i++)
    g_ptr_array_add (argv, ((Dep *) g_ptr_array_index (deps, i))->spec);
  g_ptr_array_add (argv, NULL);

  needed = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  if (capture ((const char *const *) argv->pdata, NULL, &output, &status, cancellable, NULL) &&
      output != NULL)
    {
      g_auto (GStrv) lines = g_strsplit (output, "\n", -1);

      for (guint i = 0; lines[i] != NULL; i++)
        if (*g_strstrip (lines[i]) != '\0')
          g_hash_table_add (needed, g_strdup (lines[i]));
    }

  for (guint i = 0; i < deps->len; i++)
    {
      Dep             *dep       = g_ptr_array_index (deps, i);
      const char      *sync_argv[] = { "pacman", "-Sddp", "--print-format", "%r", dep->spec, NULL };
      g_autofree char *repo      = NULL;

      if (!g_hash_table_contains (needed, dep->spec))
        {
          dep->installed = TRUE;
          continue;
        }
      if (capture (sync_argv, NULL, &repo, &status, cancellable, NULL) && status == 0 && repo != NULL)
        {
          g_strstrip (repo);
          if (strchr (repo, '\n') != NULL)
            *strchr (repo, '\n') = '\0';
          if (*repo != '\0')
            dep->repo = g_steal_pointer (&repo);
        }
    }
}

/* Downloads @base's build files from the AUR and unpacks them into @tmp
 * (as @tmp/@base) */
static gboolean
fetch_snapshot (const char   *tmp,
                const char   *base,
                GCancellable *cancellable,
                GError      **error)
{
  g_autofree char *escaped    = g_uri_escape_string (base, NULL, FALSE);
  g_autofree char *uri        = g_strdup_printf (AUR_SNAPSHOT, escaped);
  g_autofree char *tarball    = g_strdup_printf ("%s/%s.tar.gz", tmp, base);
  g_autofree char *tar_output = NULL;
  int              status     = 0;
  const char      *tar_argv[] = { "tar", "-xzf", tarball, "-C", tmp, "--no-same-owner", "--no-same-permissions", NULL };

  if (!download (uri, tarball, cancellable, error))
    return FALSE;
  if (!capture (tar_argv, NULL, &tar_output, &status, cancellable, error))
    return FALSE;
  g_unlink (tarball);
  if (status != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   _ ("Could not unpack the build files: %s"),
                   tar_output != NULL ? g_strstrip (tar_output) : "");
      return FALSE;
    }
  return TRUE;
}

/* The AUR's package base that has @name: the package of that name, else
 * the most popular one providing it (from the AUR's package list the
 * backend keeps: NAME, BASE, VERSION, DESCRIPTION, URL, PROVIDES, GUI,
 * POPULARITY). NULL for none. */
static char *
find_in_aur (GMappedFile *meta,
             const char  *name)
{
  const char      *contents = g_mapped_file_get_contents (meta);
  const char      *end      = contents + g_mapped_file_get_length (meta);
  g_autofree char *best     = NULL;
  double           best_pop = -1;
  gsize            name_len = strlen (name);

  for (const char *line = contents; line < end;)
    {
      const char *nl  = memchr (line, '\n', end - line);
      gsize       len = nl != NULL ? (gsize) (nl - line) : (gsize) (end - line);

      /* (a cheap look first: the name somewhere in the line) */
      if (len > name_len && g_strstr_len (line, len, name) != NULL)
        {
          g_autofree char *copy = g_strndup (line, len);
          g_auto (GStrv) f      = g_strsplit (copy, "\t", 8);

          if (g_strv_length (f) >= 8)
            {
              if (g_strcmp0 (f[0], name) == 0)
                return g_strdup (f[1]);
              {
                g_auto (GStrv) provides = g_strsplit (f[5], ",", -1);

                for (guint i = 0; provides[i] != NULL; i++)
                  if (strncmp (provides[i], name, name_len) == 0 &&
                      (provides[i][name_len] == '\0' || provides[i][name_len] == '='))
                    {
                      double pop = g_ascii_strtod (f[7], NULL);

                      if (pop > best_pop)
                        {
                          g_free (best);
                          best     = g_strdup (f[1]);
                          best_pop = pop;
                        }
                    }
              }
            }
        }
      line += len + 1;
    }
  return g_steal_pointer (&best);
}

#define MAX_AUR_DEPS 12

/* What the AUR's packages @prepared needs bring: each base that has one is
 * downloaded next to its folder, its own needs added to @prepared's
 * (those of the repositories installed first, those of the AUR built
 * before it), deepest first in prepared->aur_dirs */
static void
add_aur_deps (Prepared     *prepared,
              const char   *tmp,
              const char   *main_base,
              GCancellable *cancellable)
{
  g_autofree char *meta_path   = g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "aur-packages-5.tsv", NULL);
  g_autoptr (GMappedFile) meta = g_mapped_file_new (meta_path, FALSE, NULL);
  g_autoptr (GHashTable) bases = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GHashTable) specs = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GPtrArray) found  = g_ptr_array_new_with_free_func (g_free);   /* in the order found */
  g_autoptr (GHashTable) needs = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_strfreev);
  g_autoptr (GPtrArray) order  = g_ptr_array_new_with_free_func (g_free);   /* the order they are built in */

  if (meta == NULL)
    return;
  g_hash_table_add (bases, g_strdup (main_base));
  for (guint i = 0; i < prepared->deps->len; i++)
    g_hash_table_add (specs, g_strdup (((Dep *) g_ptr_array_index (prepared->deps, i))->spec));

  /* (the list grows as the dependencies' needs are added) */
  for (guint i = 0; i < prepared->deps->len; i++)
    {
      Dep             *dep  = g_ptr_array_index (prepared->deps, i);
      g_autofree char *base = NULL;
      g_autofree char *dir  = NULL;
      g_autoptr (GPtrArray) more = NULL;

      if (dep->installed || dep->repo != NULL || dep->aur != NULL)
        continue;
      base = find_in_aur (meta, dep->name);
      if (base == NULL || !is_valid_base (base))
        continue;
      dep->aur = g_strdup (base);
      if (g_hash_table_contains (bases, base))
        continue;
      if (g_hash_table_size (bases) > MAX_AUR_DEPS ||
          !fetch_snapshot (tmp, base, cancellable, NULL))
        {
          g_clear_pointer (&dep->aur, g_free);
          continue;
        }
      g_hash_table_add (bases, g_strdup (base));
      g_ptr_array_add (found, g_strdup (base));

      /* its own needs, those not listed yet; all of their names kept, for
       * the order they are built in */
      dir  = g_build_filename (tmp, base, NULL);
      more = read_srcinfo_deps (dir);
      {
        GStrvBuilder *names = g_strv_builder_new ();

        for (guint j = 0; j < more->len; j++)
          g_strv_builder_add (names, ((Dep *) g_ptr_array_index (more, j))->name);
        g_hash_table_replace (needs, g_strdup (base), g_strv_builder_end (names));
        g_strv_builder_unref (names);
      }
      for (guint j = more->len; j > 0; j--)
        {
          Dep *d = g_ptr_array_index (more, j - 1);

          if (g_hash_table_contains (specs, d->spec))
            g_ptr_array_remove_index (more, j - 1);
          else
            g_hash_table_add (specs, g_strdup (d->spec));
        }
      resolve_deps (more, cancellable);
      while (more->len > 0)
        g_ptr_array_add (prepared->deps, g_ptr_array_steal_index (more, 0));
    }

  /* built before what needs them: each base after the AUR's packages its
   * own needs name (a cycle is broken where it is met) */
  {
    g_autoptr (GHashTable) by_name = g_hash_table_new (g_str_hash, g_str_equal);
    g_autoptr (GHashTable) state   = g_hash_table_new (g_str_hash, g_str_equal);   /* 1 visiting, 2 done */
    g_autoptr (GPtrArray) stack    = g_ptr_array_new ();

    for (guint i = 0; i < prepared->deps->len; i++)
      {
        Dep *dep = g_ptr_array_index (prepared->deps, i);

        if (dep->aur != NULL)
          g_hash_table_insert (by_name, dep->name, dep->aur);
      }
    for (guint i = 0; i < found->len; i++)
      {
        g_ptr_array_add (stack, g_ptr_array_index (found, i));
        while (stack->len > 0)
          {
            const char *base  = g_ptr_array_index (stack, stack->len - 1);
            guint       st    = GPOINTER_TO_UINT (g_hash_table_lookup (state, base));
            char      **names = g_hash_table_lookup (needs, base);
            gboolean    waits = FALSE;

            if (st == 2)
              {
                g_ptr_array_remove_index (stack, stack->len - 1);
                continue;
              }
            g_hash_table_insert (state, (gpointer) base, GUINT_TO_POINTER (1));
            for (guint j = 0; names != NULL && names[j] != NULL; j++)
              {
                const char *need = g_hash_table_lookup (by_name, names[j]);

                if (need != NULL && g_strcmp0 (need, base) != 0 &&
                    g_hash_table_contains (needs, need) &&
                    GPOINTER_TO_UINT (g_hash_table_lookup (state, need)) == 0)
                  {
                    g_ptr_array_add (stack, (gpointer) need);
                    waits = TRUE;
                    break;
                  }
              }
            if (waits)
              continue;
            g_hash_table_insert (state, (gpointer) base, GUINT_TO_POINTER (2));
            g_ptr_array_add (order, g_strdup (base));
            g_ptr_array_remove_index (stack, stack->len - 1);
          }
      }
  }

  for (guint i = 0; i < order->len; i++)
    {
      const char      *base     = g_ptr_array_index (order, i);
      g_autofree char *dir      = g_build_filename (tmp, base, NULL);
      g_autofree char *pkgbuild = g_build_filename (dir, "PKGBUILD", NULL);
      g_autofree char *contents = NULL;
      gsize            length   = 0;
      g_autoptr (GPtrArray) names = g_ptr_array_new_with_free_func (g_free);

      if (!g_file_get_contents (pkgbuild, &contents, &length, NULL))
        continue;
      g_ptr_array_add (prepared->aur_dirs, g_strdup (dir));
      g_ptr_array_add (prepared->aur_shas,
                       g_compute_checksum_for_data (G_CHECKSUM_SHA256, (const guchar *) contents, length));
      list_files (dir, NULL, 0, names);
      g_ptr_array_sort (names, file_order);
      for (guint j = 0; j < names->len; j++)
        {
          const char *name = g_ptr_array_index (names, j);

          g_ptr_array_add (prepared->files, g_strdup_printf ("%s/%s", base, name));
          g_ptr_array_add (prepared->paths, g_build_filename (dir, name, NULL));
        }
    }
}

static void
prepare_thread (GTask        *task,
                gpointer      source_object,
                BzPacmanEntry *entry,
                GCancellable *cancellable)
{
  g_autoptr (GError) local_error = NULL;
  g_autofree char *root          = NULL;
  g_autofree char *tmp           = NULL;
  g_autofree char *pkgbuild      = NULL;
  g_autofree char *contents      = NULL;
  g_autoptr (GPtrArray) missing  = NULL;
  g_autoptr (GPtrArray) tools    = NULL;
  const char *base               = bz_pacman_entry_get_base (entry);
  Prepared   *prepared           = NULL;
  gsize       length             = 0;

  if (base == NULL)
    base = bz_pacman_entry_get_name (entry);
  if (!is_valid_base (base))
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                               _ ("“%s” is not a name the AUR gives packages"), base);
      return;
    }

  root = g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "aur", NULL);
  if (g_mkdir_with_parents (root, 0700) != 0)
    {
      g_task_return_new_error (task, G_IO_ERROR, g_io_error_from_errno (errno),
                               "Could not make %s: %s", root, g_strerror (errno));
      return;
    }
  prune_downloads (root);

  tmp = g_strdup_printf ("%s/%s-XXXXXX", root, base);
  if (g_mkdtemp (tmp) == NULL)
    {
      g_task_return_new_error (task, G_IO_ERROR, g_io_error_from_errno (errno),
                               "Could not make a folder in %s: %s", root, g_strerror (errno));
      return;
    }

  if (!fetch_snapshot (tmp, base, cancellable, &local_error))
    {
      g_task_return_error (task, g_steal_pointer (&local_error));
      return;
    }

  prepared      = g_new0 (Prepared, 1);
  prepared->dir = g_build_filename (tmp, base, NULL);
  pkgbuild      = g_build_filename (prepared->dir, "PKGBUILD", NULL);
  if (!g_file_get_contents (pkgbuild, &contents, &length, NULL))
    {
      prepared_free (prepared);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                               _ ("The AUR has no build script for %s"), base);
      return;
    }
  prepared->sha256 = g_compute_checksum_for_data (G_CHECKSUM_SHA256, (const guchar *) contents, length);

  prepared->files = g_ptr_array_new_with_free_func (g_free);
  list_files (prepared->dir, NULL, 0, prepared->files);
  g_ptr_array_sort (prepared->files, file_order);
  prepared->paths = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; i < prepared->files->len; i++)
    g_ptr_array_add (prepared->paths, g_build_filename (prepared->dir, g_ptr_array_index (prepared->files, i), NULL));
  prepared->aur_dirs = g_ptr_array_new_with_free_func (g_free);
  prepared->aur_shas = g_ptr_array_new_with_free_func (g_free);

  /* (the Arch container made first, when it builds there: the first time,
   * minutes) */
  if (bz_distrobox_aur_wanted ())
    {
      g_autoptr (GError) box_error = NULL;

      if (!bz_distrobox_ensure (BZ_BOX_ARCH, NULL, NULL, cancellable, &box_error))
        {
          prepared_free (prepared);
          g_task_return_error (task, g_steal_pointer (&box_error));
          return;
        }
    }
  prepared->deps = read_srcinfo_deps (prepared->dir);
  resolve_deps (prepared->deps, cancellable);
  /* (those only the AUR has: built first, their files shown too) */
  add_aur_deps (prepared, tmp, base, cancellable);
  prepared->replaces = read_srcinfo_replaces (prepared->dir);

  /* what would stop the build */
  tools = g_ptr_array_new_with_free_func (g_free);
  /* (the Arch container has its own, set up when it was made) */
  for (const char *const *tool = (const char *const[]) { "makepkg", "fakeroot", "pkexec", NULL };
       *tool != NULL && !bz_distrobox_aur_wanted (); tool++)
    {
      g_autofree char *found = g_find_program_in_path (*tool);

      if (found == NULL)
        g_ptr_array_add (tools, g_strdup (*tool));
    }
  missing = g_ptr_array_new ();
  for (guint i = 0; i < prepared->deps->len; i++)
    {
      Dep *dep = g_ptr_array_index (prepared->deps, i);

      if (!dep->installed && dep->repo == NULL && dep->aur == NULL)
        g_ptr_array_add (missing, dep->name);
    }
  if (tools->len > 0)
    {
      g_ptr_array_add (tools, NULL);
      {
        g_autofree char *list = g_strjoinv (", ", (char **) tools->pdata);

        prepared->blocker = g_strdup_printf (
            _ ("Building needs %s, which come with the base-devel group: "
               "install it with “sudo pacman -S --needed base-devel”"),
            list);
      }
    }
  else if (missing->len > 0)
    {
      g_ptr_array_add (missing, NULL);
      {
        g_autofree char *list = g_strjoinv (", ", (char **) missing->pdata);

        prepared->blocker = g_strdup_printf (
            g_dngettext (NULL,
                         "It also needs %s, which neither the repositories nor the AUR have",
                         "It also needs %s, which neither the repositories nor the AUR have",
                         missing->len - 1),
            list);
      }
    }

  g_task_return_pointer (task, prepared, (GDestroyNotify) prepared_free);
}

/* ------------------------------------------------------------------ */
/* the dialog */

typedef struct
{
  BzPacmanEntry    *entry;
  DexPromise       *promise;
  GCancellable     *cancellable;
  Prepared         *prepared;
  gboolean          answered;

  AdwDialog        *dialog;
  GtkStack         *stack;
  AdwStatusPage    *failed;
  GtkWidget        *build_button;
  GtkWidget        *blocker_box;
  GtkLabel         *blocker_label;
  GtkWidget        *replaces_box;
  GtkLabel         *replaces_label;
  AdwExpanderRow   *deps_row;
  GtkDropDown      *files;
  GtkSourceBuffer  *buffer;
  GtkSourceView    *view;
} Ui;

static void
ui_free (Ui *ui)
{
  g_cancellable_cancel (ui->cancellable);
  if (!ui->answered)
    dex_promise_resolve_boolean (ui->promise, FALSE);
  g_clear_object (&ui->entry);
  dex_clear (&ui->promise);
  g_clear_object (&ui->cancellable);
  g_clear_pointer (&ui->prepared, prepared_free);
  g_free (ui);
}

/* What was prepared (downloaded, its dependencies found), recorded as
 * reviewed for @entry: what building it may use */
static void
put_prepared (BzPacmanEntry *entry,
              Prepared      *prepared)
{
  Review    *review = g_new0 (Review, 1);
  GPtrArray *repo   = g_ptr_array_new ();

  for (guint i = 0; i < prepared->deps->len; i++)
    {
      Dep *dep = g_ptr_array_index (prepared->deps, i);

      if (!dep->installed && dep->repo != NULL)
        g_ptr_array_add (repo, g_strdup (dep->spec));
    }
  g_ptr_array_add (repo, NULL);

  review->dir       = g_strdup (prepared->dir);
  review->repo_deps = (char **) g_ptr_array_free (repo, FALSE);
  {
    GPtrArray *replaces = g_ptr_array_new ();

    for (guint i = 0; i < prepared->replaces->len; i++)
      g_ptr_array_add (replaces, g_strdup (g_ptr_array_index (prepared->replaces, i)));
    g_ptr_array_add (replaces, NULL);
    review->replaces = (char **) g_ptr_array_free (replaces, FALSE);
  }
  {
    GPtrArray *dirs = g_ptr_array_new ();
    GPtrArray *shas = g_ptr_array_new ();

    for (guint i = 0; i < prepared->aur_dirs->len; i++)
      {
        g_ptr_array_add (dirs, g_strdup (g_ptr_array_index (prepared->aur_dirs, i)));
        g_ptr_array_add (shas, g_strdup (g_ptr_array_index (prepared->aur_shas, i)));
      }
    g_ptr_array_add (dirs, NULL);
    g_ptr_array_add (shas, NULL);
    review->aur_dirs = (char **) g_ptr_array_free (dirs, FALSE);
    review->aur_shas = (char **) g_ptr_array_free (shas, FALSE);
  }
  review->sha256    = g_strdup (prepared->sha256);
  review_put (bz_entry_get_unique_id (BZ_ENTRY (entry)), review);
}

static void
answer (Ui      *ui,
        gboolean build)
{
  if (ui->answered)
    return;
  ui->answered = TRUE;

  if (build && ui->prepared != NULL)
    put_prepared (ui->entry, ui->prepared);
  dex_promise_resolve_boolean (ui->promise, build);
}

/* ------------------------------------------------------------------ */
/* the build files' colours */

/* The style Flamingo has applied (~/.config/flamingo/theme.json): its text
 * colour, its accent, and its palette's red, green, yellow… for the
 * syntax, as Flamingo Files' text preview has them (its textscheme.rs).
 * No background of their own: the text sits on the dialog's card. With
 * GNOME's own style, or without Flamingo, Adwaita's colours. */
#define FLAMINGO_SCHEME "flamingo-store-text"

typedef struct
{
  guint8 r, g, b;
} Rgb;

static gboolean
parse_rgb (const char *s,
           Rgb        *out)
{
  char   hex[7] = { 0 };
  guint  v      = 0;
  gsize  len    = 0;

  if (s == NULL)
    return FALSE;
  while (g_ascii_isspace (*s))
    s++;
  if (*s++ != '#')
    return FALSE;
  len = strspn (s, "0123456789abcdefABCDEF");
  if (len == 3)
    for (guint i = 0; i < 3; i++)
      hex[2 * i] = hex[2 * i + 1] = s[i];
  else if (len >= 6)
    memcpy (hex, s, 6);
  else
    return FALSE;
  v      = (guint) g_ascii_strtoull (hex, NULL, 16);
  out->r = (v >> 16) & 0xff;
  out->g = (v >> 8) & 0xff;
  out->b = v & 0xff;
  return TRUE;
}

/* @a over @b, @t of the way (0: b, 1: a) */
static Rgb
mix (Rgb    a,
     Rgb    b,
     double t)
{
  return (Rgb) { (guint8) round (a.r * t + b.r * (1 - t)),
                 (guint8) round (a.g * t + b.g * (1 - t)),
                 (guint8) round (a.b * t + b.b * (1 - t)) };
}

static double
luma (Rgb c)
{
  return (0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b) / 255.0;
}

static gboolean
role (JsonObject *roles,
      const char *key,
      Rgb        *out)
{
  return roles != NULL && json_object_has_member (roles, key) &&
         JSON_NODE_HOLDS_VALUE (json_object_get_member (roles, key)) &&
         parse_rgb (json_object_get_string_member (roles, key), out);
}

/* The palette's colour named one of @aliases (Red, Peach…), else the role
 * libadwaita knows, else the accent */
static Rgb
named (JsonArray        *names,
       JsonArray        *colors,
       JsonObject       *roles,
       const char *const *aliases,
       const char       *role_key,
       Rgb               accent)
{
  Rgb found = accent;

  for (guint a = 0; aliases[a] != NULL; a++)
    for (guint i = 0; names != NULL && colors != NULL && i < json_array_get_length (names); i++)
      {
        const char      *name = json_array_get_string_element (names, i);
        g_autofree char *down = name != NULL ? g_ascii_strdown (name, -1) : NULL;

        if (g_strcmp0 (down, aliases[a]) == 0 && i < json_array_get_length (colors) &&
            parse_rgb (json_array_get_string_element (colors, i), &found))
          return found;
      }
  if (role (roles, role_key, &found))
    return found;
  return accent;
}

static char *
hex (Rgb c)
{
  return g_strdup_printf ("#%02x%02x%02x", c.r, c.g, c.b);
}

/* The scheme for Flamingo's style, or NULL for GNOME's own (or none) */
static char *
flamingo_scheme_xml (void)
{
  g_autofree char *path      = g_build_filename (g_get_user_config_dir (), "flamingo", "theme.json", NULL);
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_autoptr (GString) xml    = NULL;
  JsonObject *theme          = NULL;
  JsonObject *roles          = NULL;
  JsonArray  *names          = NULL;
  JsonArray  *colors         = NULL;
  const char *id             = NULL;
  Rgb         bg, fg, accent, red, green, yellow, blue, purple, orange, aqua, dim;
  gboolean    dark           = FALSE;

  if (!json_parser_load_from_file (parser, path, NULL) ||
      !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    return NULL;
  theme = json_node_get_object (json_parser_get_root (parser));
  id    = json_object_has_member (theme, "id") ? json_object_get_string_member (theme, "id") : NULL;
  if (id == NULL || *id == '\0' || g_str_equal (id, "default") || g_str_equal (id, "light") ||
      g_str_equal (id, "dark") || g_str_equal (id, "none"))
    return NULL;
  roles = json_object_has_member (theme, "roles") ? json_object_get_object_member (theme, "roles") : NULL;
  if ((!role (roles, "view-bg-color", &bg) && !role (roles, "window-bg-color", &bg)) ||
      (!role (roles, "view-fg-color", &fg) && !role (roles, "window-fg-color", &fg)))
    return NULL;
  dark = json_object_has_member (theme, "dark") ? json_object_get_boolean_member (theme, "dark") : luma (bg) < 0.5;
  if (!role (roles, "accent", &accent) && !role (roles, "accent-bg-color", &accent))
    accent = dark ? (Rgb) { 0x78, 0xae, 0xed } : (Rgb) { 0x35, 0x84, 0xe4 };
  names  = json_object_has_member (theme, "accent_names") ? json_object_get_array_member (theme, "accent_names") : NULL;
  colors = json_object_has_member (theme, "accents") ? json_object_get_array_member (theme, "accents") : NULL;

#define NAMED(key, ...) named (names, colors, roles, (const char *const[]) { __VA_ARGS__, NULL }, key, accent)
  red    = NAMED ("red-1", "red", "maroon");
  green  = NAMED ("green-1", "green");
  yellow = NAMED ("yellow-1", "yellow");
  blue   = NAMED ("blue-1", "blue", "sapphire", "sky");
  purple = NAMED ("purple-1", "purple", "mauve", "violet", "magenta", "pink");
  orange = NAMED ("orange-1", "orange", "peach");
  aqua   = NAMED ("blue-2", "aqua", "teal", "cyan");
#undef NAMED
  dim = mix (fg, bg, 0.45);

  xml = g_string_new (NULL);
  g_string_append_printf (xml,
                          "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                          "<style-scheme id=\"" FLAMINGO_SCHEME "\" name=\"Flamingo\" version=\"1.0\" parent-scheme=\"%s\">\n",
                          dark ? "Adwaita-dark" : "Adwaita");
  {
    g_autofree char *c_fg  = hex (fg);
    g_autofree char *c_dim = hex (dim);
    g_autofree char *c_sel = hex (mix (accent, bg, 0.35));
    g_autofree char *c_su  = hex (mix (accent, bg, 0.22));
    g_autofree char *c_bm  = hex (mix (accent, bg, 0.3));
    g_autofree char *c_sm  = hex (mix (yellow, bg, 0.35));
    g_autofree char *c_red = hex (red), *c_green = hex (green), *c_yellow = hex (yellow);
    g_autofree char *c_blue = hex (blue), *c_purple = hex (purple), *c_orange = hex (orange), *c_aqua = hex (aqua);
    const char *styles[][2] = {
      { "text", g_strdup_printf ("foreground=\"%s\"", c_fg) },
      { "selection", g_strdup_printf ("foreground=\"%s\" background=\"%s\"", c_fg, c_sel) },
      { "selection-unfocused", g_strdup_printf ("foreground=\"%s\" background=\"%s\"", c_fg, c_su) },
      { "cursor", g_strdup_printf ("foreground=\"%s\"", c_fg) },
      { "current-line", g_strdup ("") },
      { "line-numbers", g_strdup_printf ("foreground=\"%s\"", c_dim) },
      { "current-line-number", g_strdup_printf ("foreground=\"%s\"", c_fg) },
      { "background-pattern", g_strdup ("") },
      { "bracket-match", g_strdup_printf ("background=\"%s\" bold=\"true\"", c_bm) },
      { "search-match", g_strdup_printf ("background=\"%s\"", c_sm) },
      { "def:comment", g_strdup_printf ("foreground=\"%s\" italic=\"true\"", c_dim) },
      { "def:shebang", g_strdup_printf ("foreground=\"%s\" bold=\"true\"", c_dim) },
      { "def:doc-comment-element", g_strdup_printf ("foreground=\"%s\" bold=\"true\"", c_dim) },
      { "def:keyword", g_strdup_printf ("foreground=\"%s\" bold=\"true\"", c_red) },
      { "def:statement", g_strdup_printf ("foreground=\"%s\"", c_red) },
      { "def:type", g_strdup_printf ("foreground=\"%s\"", c_yellow) },
      { "def:string", g_strdup_printf ("foreground=\"%s\"", c_green) },
      { "def:special-char", g_strdup_printf ("foreground=\"%s\"", c_aqua) },
      { "def:number", g_strdup_printf ("foreground=\"%s\"", c_purple) },
      { "def:constant", g_strdup_printf ("foreground=\"%s\"", c_purple) },
      { "def:boolean", g_strdup_printf ("foreground=\"%s\"", c_purple) },
      { "def:special-constant", g_strdup_printf ("foreground=\"%s\"", c_purple) },
      { "def:function", g_strdup_printf ("foreground=\"%s\"", c_blue) },
      { "def:builtin", g_strdup_printf ("foreground=\"%s\"", c_orange) },
      { "def:preprocessor", g_strdup_printf ("foreground=\"%s\"", c_aqua) },
      { "def:identifier", g_strdup_printf ("foreground=\"%s\"", c_fg) },
      { "def:net-address", g_strdup_printf ("foreground=\"%s\" underline=\"single\"", c_blue) },
      { "def:error", g_strdup_printf ("foreground=\"%s\" underline=\"error\"", c_red) },
      { "def:warning", g_strdup_printf ("foreground=\"%s\"", c_orange) },
      { "def:note", g_strdup_printf ("foreground=\"%s\" bold=\"true\"", c_yellow) },
      { "def:heading", g_strdup_printf ("foreground=\"%s\" bold=\"true\"", c_blue) },
      { "def:link-text", g_strdup_printf ("foreground=\"%s\"", c_blue) },
      { "def:emphasis", g_strdup ("italic=\"true\"") },
      { "def:strong-emphasis", g_strdup ("bold=\"true\"") },
      { "diff:added-line", g_strdup_printf ("foreground=\"%s\"", c_green) },
      { "diff:removed-line", g_strdup_printf ("foreground=\"%s\"", c_red) },
      { "diff:changed-line", g_strdup_printf ("foreground=\"%s\"", c_yellow) },
      { "diff:location", g_strdup_printf ("foreground=\"%s\"", c_purple) },
    };

    for (guint i = 0; i < G_N_ELEMENTS (styles); i++)
      {
        g_string_append_printf (xml, "  <style name=\"%s\" %s/>\n", styles[i][0], styles[i][1]);
        g_free ((char *) styles[i][1]);
      }
  }
  g_string_append (xml, "</style-scheme>\n");
  return g_string_free (g_steal_pointer (&xml), FALSE);
}

/* Adwaita's colours for the syntax, but no background of their own (a
 * stock scheme paints its own grey whatever the theme) */
#define PLAIN_SCHEME_XML                                                             \
  "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"                                     \
  "<style-scheme id=\"%s\" name=\"%s\" version=\"1.0\" parent-scheme=\"%s\">\n"      \
  "  <style name=\"text\"/>\n"                                                       \
  "  <style name=\"line-numbers\"/>\n"                                               \
  "  <style name=\"current-line\"/>\n"                                               \
  "  <style name=\"current-line-number\"/>\n"                                        \
  "  <style name=\"background-pattern\"/>\n"                                         \
  "</style-scheme>\n"

/* Writes @contents into @path when it differs; whether it did */
static gboolean
write_if_changed (const char *path,
                  const char *contents)
{
  g_autofree char *had = NULL;

  if (g_file_get_contents (path, &had, NULL, NULL) && g_strcmp0 (had, contents) == 0)
    return FALSE;
  g_file_set_contents (path, contents, -1, NULL);
  return TRUE;
}

/* The scheme as of now: a style changed since the last dialog is picked up
 * by the next one */
static GtkSourceStyleScheme *
themed_scheme (gboolean dark)
{
  static gboolean              searching = FALSE;
  GtkSourceStyleSchemeManager *manager   = gtk_source_style_scheme_manager_get_default ();
  g_autofree char             *dir       = g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "styles", NULL);
  g_autofree char             *xml       = flamingo_scheme_xml ();
  GtkSourceStyleScheme        *scheme    = NULL;
  gboolean                     changed   = FALSE;

  g_mkdir_with_parents (dir, 0755);
  for (guint i = 0; i < 2; i++)
    {
      const char      *id       = i == 0 ? "flamingo-store" : "flamingo-store-dark";
      g_autofree char *contents = g_strdup_printf (PLAIN_SCHEME_XML, id, id, i == 0 ? "Adwaita" : "Adwaita-dark");
      g_autofree char *name     = g_strconcat (id, ".xml", NULL);
      g_autofree char *path     = g_build_filename (dir, name, NULL);

      changed |= write_if_changed (path, contents);
    }
  if (xml != NULL)
    {
      g_autofree char *path = g_build_filename (dir, FLAMINGO_SCHEME ".xml", NULL);

      changed |= write_if_changed (path, xml);
    }

  if (!searching)
    {
      gtk_source_style_scheme_manager_append_search_path (manager, dir);
      searching = TRUE;
    }
  else if (changed)
    gtk_source_style_scheme_manager_force_rescan (manager);

  if (xml != NULL)
    scheme = gtk_source_style_scheme_manager_get_scheme (manager, FLAMINGO_SCHEME);
  if (scheme == NULL)
    scheme = gtk_source_style_scheme_manager_get_scheme (manager, dark ? "flamingo-store-dark" : "flamingo-store");
  if (scheme == NULL)
    scheme = gtk_source_style_scheme_manager_get_scheme (manager, dark ? "Adwaita-dark" : "Adwaita");
  return scheme;
}

static void
update_scheme (Ui *ui)
{
  AdwStyleManager *style = adw_style_manager_get_default ();

  gtk_source_buffer_set_style_scheme (ui->buffer, themed_scheme (adw_style_manager_get_dark (style)));
}

static void
dark_changed (AdwStyleManager *style,
              GParamSpec      *pspec,
              GtkSourceBuffer *buffer)
{
  Ui *ui = g_object_get_data (G_OBJECT (buffer), "ui");

  if (ui != NULL)
    update_scheme (ui);
}

static void
show_file (Ui *ui)
{
  GtkSourceLanguageManager *languages = gtk_source_language_manager_get_default ();
  GtkSourceLanguage        *language  = NULL;
  g_autofree char *path               = NULL;
  g_autofree char *contents           = NULL;
  const char      *name               = NULL;
  gsize            length             = 0;
  guint            selected           = gtk_drop_down_get_selected (ui->files);

  if (ui->prepared == NULL || selected >= ui->prepared->files->len)
    return;
  name = g_ptr_array_index (ui->prepared->files, selected);
  path = g_strdup (g_ptr_array_index (ui->prepared->paths, selected));

  {
    GStatBuf st = { 0 };

    if (g_lstat (path, &st) == 0 && S_ISLNK (st.st_mode))
      {
        g_autofree char *target = g_file_read_link (path, NULL);
        g_autofree char *text   = g_strdup_printf (_ ("A link to %s"), target != NULL ? target : "?");

        gtk_text_buffer_set_text (GTK_TEXT_BUFFER (ui->buffer), text, -1);
        gtk_source_buffer_set_language (ui->buffer, NULL);
        return;
      }
  }

  if (!g_file_get_contents (path, &contents, &length, NULL) ||
      length > MAX_FILE_SIZE || !g_utf8_validate_len (contents, length, NULL))
    {
      g_autofree char *size = g_format_size (length);
      g_autofree char *text = g_strdup_printf (_ ("Not a text file (%s)"), size);

      gtk_text_buffer_set_text (GTK_TEXT_BUFFER (ui->buffer), text, -1);
      gtk_source_buffer_set_language (ui->buffer, NULL);
      return;
    }

  /* the PKGBUILD and install scripts are bash */
  if (g_strcmp0 (name, "PKGBUILD") == 0 || g_str_has_suffix (name, ".install") ||
      g_str_has_suffix (name, ".sh"))
    language = gtk_source_language_manager_get_language (languages, "sh");
  else
    language = gtk_source_language_manager_guess_language (languages, name, NULL);

  gtk_source_buffer_set_language (ui->buffer, language);
  gtk_text_buffer_set_text (GTK_TEXT_BUFFER (ui->buffer), contents, length);
  {
    GtkTextIter start;

    gtk_text_buffer_get_start_iter (GTK_TEXT_BUFFER (ui->buffer), &start);
    gtk_text_buffer_place_cursor (GTK_TEXT_BUFFER (ui->buffer), &start);
    gtk_text_view_scroll_to_iter (GTK_TEXT_VIEW (ui->view), &start, 0.0, FALSE, 0.0, 0.0);
  }
}

static void
file_selected (GtkDropDown *files,
               GParamSpec  *pspec,
               Ui          *ui)
{
  show_file (ui);
}

static void
fill_deps (Ui *ui)
{
  guint n_repo  = 0;
  guint n_aur   = 0;
  guint n_build = 0;

  for (guint i = 0; i < ui->prepared->deps->len; i++)
    {
      Dep       *dep  = g_ptr_array_index (ui->prepared->deps, i);
      GtkWidget *row  = adw_action_row_new ();
      GtkWidget *icon = NULL;
      g_autofree char *subtitle = NULL;

      if (dep->installed)
        subtitle = g_strdup (_ ("Installed"));
      else if (dep->repo != NULL)
        {
          /* Translators: a dependency to install first: "From extra" */
          subtitle = g_strdup_printf (_ ("From %s"), dep->repo);
          n_repo++;
        }
      else if (dep->aur != NULL)
        {
          /* Translators: a dependency only the AUR has, built first;
           * its files are in the list below, under its name */
          subtitle = g_strdup_printf (_ ("Built first from the AUR (%s, its files are below)"), dep->aur);
          n_build++;
        }
      else
        {
          subtitle = g_strdup (_ ("Not in the repositories or the AUR"));
          n_aur++;
        }

      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), dep->spec);
      adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
      adw_action_row_set_subtitle (ADW_ACTION_ROW (row), subtitle);
      icon = gtk_image_new_from_icon_name (
          dep->installed       ? "object-select-symbolic"
          : dep->repo != NULL  ? "folder-download-symbolic"
          : dep->aur != NULL   ? "system-run-symbolic"
                               : "dialog-warning-symbolic");
      if (!dep->installed && dep->repo == NULL && dep->aur == NULL)
        gtk_widget_add_css_class (icon, "warning");
      else if (dep->installed)
        gtk_widget_add_css_class (icon, "dimmed");
      adw_action_row_add_prefix (ADW_ACTION_ROW (row), icon);
      adw_expander_row_add_row (ui->deps_row, row);
    }

  if (ui->prepared->deps->len == 0)
    adw_expander_row_set_subtitle (ui->deps_row, _ ("None"));
  else if (n_aur > 0)
    adw_expander_row_set_subtitle (ui->deps_row, _ ("Some are not in the repositories or the AUR"));
  else if (n_build > 0)
    {
      g_autofree char *text = g_strdup_printf (
          g_dngettext (NULL, "%u to build from the AUR first, %u from the repositories",
                       "%u to build from the AUR first, %u from the repositories", n_build),
          n_build, n_repo);

      adw_expander_row_set_subtitle (ui->deps_row, text);
    }
  else if (n_repo > 0)
    {
      g_autofree char *text = g_strdup_printf (
          g_dngettext (NULL, "%u to install from the repositories first",
                       "%u to install from the repositories first", n_repo),
          n_repo);

      adw_expander_row_set_subtitle (ui->deps_row, text);
    }
  else
    adw_expander_row_set_subtitle (ui->deps_row, _ ("All installed"));
  gtk_widget_set_sensitive (GTK_WIDGET (ui->deps_row), ui->prepared->deps->len > 0);
}

/* (the task holds the dialog, @object, so its Ui lives until here) */
static void
prepared_cb (GObject      *object,
             GAsyncResult *result,
             gpointer      user_data)
{
  g_autoptr (GError) local_error = NULL;
  Ui       *ui                   = g_object_get_data (object, "ui");
  Prepared *prepared             = NULL;

  prepared = g_task_propagate_pointer (G_TASK (result), &local_error);
  if (ui == NULL || g_cancellable_is_cancelled (ui->cancellable))
    {
      g_clear_pointer (&prepared, prepared_free);
      return;
    }
  if (prepared == NULL)
    {
      adw_status_page_set_description (ui->failed, local_error->message);
      gtk_stack_set_visible_child_name (ui->stack, "failed");
      return;
    }
  ui->prepared = prepared;

  {
    g_autoptr (GPtrArray) names = g_ptr_array_new ();
    g_autoptr (GtkStringList) list = NULL;

    for (guint i = 0; i < prepared->files->len; i++)
      g_ptr_array_add (names, g_ptr_array_index (prepared->files, i));
    g_ptr_array_add (names, NULL);
    list = gtk_string_list_new ((const char *const *) names->pdata);
    gtk_drop_down_set_model (ui->files, G_LIST_MODEL (list));
    gtk_drop_down_set_selected (ui->files, 0);
  }
  show_file (ui);
  fill_deps (ui);

  if (prepared->blocker != NULL)
    {
      gtk_label_set_text (ui->blocker_label, prepared->blocker);
      gtk_widget_set_visible (ui->blocker_box, TRUE);
    }
  if (prepared->replaces->len > 0)
    {
      g_autoptr (GPtrArray) names = g_ptr_array_copy (prepared->replaces, NULL, NULL);
      g_autofree char *list       = NULL;
      g_autofree char *text       = NULL;

      g_ptr_array_add (names, NULL);
      list = g_strjoinv (", ", (char **) names->pdata);
      text = g_strdup_printf (
          g_dngettext (NULL,
                       "It replaces %s, which is installed and conflicts with it: installing it removes it",
                       "It replaces %s, which are installed and conflict with it: installing it removes them",
                       prepared->replaces->len),
          list);
      gtk_label_set_text (ui->replaces_label, text);
      gtk_widget_set_visible (ui->replaces_box, TRUE);
    }
  gtk_widget_set_sensitive (ui->build_button, prepared->blocker == NULL);
  gtk_stack_set_visible_child_name (ui->stack, "review");
}

static void
build_clicked (GtkButton *button,
               Ui        *ui)
{
  answer (ui, TRUE);
  adw_dialog_close (ui->dialog);
}

static void
cancel_clicked (GtkButton *button,
                Ui        *ui)
{
  answer (ui, FALSE);
  adw_dialog_close (ui->dialog);
}

static void
aur_page_clicked (GtkButton *button,
                  Ui        *ui)
{
  g_autofree char *escaped = g_uri_escape_string (bz_pacman_entry_get_name (ui->entry), NULL, FALSE);
  g_autofree char *uri     = g_strdup_printf (AUR_PACKAGE_PAGE, escaped);
  g_autoptr (GtkUriLauncher) launcher = gtk_uri_launcher_new (uri);

  gtk_uri_launcher_launch (launcher, GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (button))),
                           NULL, NULL, NULL);
}

static void
dialog_closed (AdwDialog *dialog,
               Ui        *ui)
{
  answer (ui, FALSE);
  g_cancellable_cancel (ui->cancellable);
}

static GtkWidget *
make_notice (const char *icon_name,
             const char *css_class,
             GtkLabel  **out_label)
{
  GtkWidget *box   = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *icon  = gtk_image_new_from_icon_name (icon_name);
  GtkWidget *label = gtk_label_new (NULL);

  gtk_widget_add_css_class (box, "aur-review-notice");
  gtk_widget_add_css_class (box, css_class);
  gtk_widget_set_valign (icon, GTK_ALIGN_START);
  gtk_label_set_wrap (GTK_LABEL (label), TRUE);
  gtk_label_set_xalign (GTK_LABEL (label), 0.0);
  gtk_widget_set_hexpand (label, TRUE);
  gtk_box_append (GTK_BOX (box), icon);
  gtk_box_append (GTK_BOX (box), label);
  *out_label = GTK_LABEL (label);
  return box;
}

DexFuture *
bz_aur_review_show (GtkWidget     *parent,
                    BzPacmanEntry *entry)
{
  g_autoptr (GTask) task = NULL;
  Ui        *ui          = NULL;
  GtkWidget *toolbar     = NULL;
  GtkWidget *header      = NULL;
  GtkWidget *loading     = NULL;
  GtkWidget *review      = NULL;
  GtkWidget *bottom      = NULL;
  GtkWidget *button      = NULL;
  GtkWidget *widget      = NULL;
  GtkWidget *list        = NULL;
  GtkWidget *files_bar   = NULL;
  GtkWidget *scroller    = NULL;
  GtkLabel  *label       = NULL;
  g_autofree char *subtitle = NULL;

  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (entry), NULL);

  ui              = g_new0 (Ui, 1);
  ui->entry       = g_object_ref (entry);
  ui->promise     = dex_promise_new ();
  ui->cancellable = g_cancellable_new ();

  ui->dialog = adw_dialog_new ();
  adw_dialog_set_title (ui->dialog, _ ("Review Build Files"));
  adw_dialog_set_content_width (ui->dialog, 760);
  adw_dialog_set_content_height (ui->dialog, 680);
  g_object_set_data_full (G_OBJECT (ui->dialog), "ui", ui, (GDestroyNotify) ui_free);

  toolbar = adw_toolbar_view_new ();
  header  = adw_header_bar_new ();
  subtitle = g_strdup_printf ("%s %s", bz_pacman_entry_get_name (entry),
                              bz_pacman_entry_get_version (entry) != NULL ? bz_pacman_entry_get_version (entry) : "");
  adw_header_bar_set_title_widget (ADW_HEADER_BAR (header),
                                   adw_window_title_new (_ ("Review Build Files"), g_strstrip (subtitle)));
  adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar), header);

  /* the stack: downloading, failed, the review */
  ui->stack = GTK_STACK (gtk_stack_new ());
  gtk_stack_set_transition_type (ui->stack, GTK_STACK_TRANSITION_TYPE_CROSSFADE);

  loading = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_valign (loading, GTK_ALIGN_CENTER);
  widget = adw_spinner_new ();
  gtk_widget_set_size_request (widget, 32, 32);
  gtk_box_append (GTK_BOX (loading), widget);
  widget = gtk_label_new (_ ("Downloading the build files…"));
  gtk_widget_add_css_class (widget, "dimmed");
  gtk_box_append (GTK_BOX (loading), widget);
  gtk_stack_add_named (ui->stack, loading, "loading");

  ui->failed = ADW_STATUS_PAGE (adw_status_page_new ());
  adw_status_page_set_icon_name (ui->failed, "network-error-symbolic");
  adw_status_page_set_title (ui->failed, _ ("Could Not Get the Build Files"));
  gtk_stack_add_named (ui->stack, GTK_WIDGET (ui->failed), "failed");

  review = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start (review, 12);
  gtk_widget_set_margin_end (review, 12);
  gtk_widget_set_margin_top (review, 6);
  gtk_widget_set_margin_bottom (review, 12);

  widget = make_notice ("dialog-warning-symbolic", "warning", &label);
  gtk_label_set_text (label,
                      _ ("Packages from the AUR are shared by its users and are not checked by Arch Linux. "
                         "Building runs these files on your computer with your account’s rights, and the "
                         "package they make is installed with full access to your system. Only continue "
                         "if you have read them and trust them."));
  gtk_box_append (GTK_BOX (review), widget);

  ui->blocker_box = make_notice ("action-unavailable-symbolic", "error", &ui->blocker_label);
  gtk_widget_set_visible (ui->blocker_box, FALSE);
  gtk_box_append (GTK_BOX (review), ui->blocker_box);

  ui->replaces_box = make_notice ("dialog-warning-symbolic", "warning", &ui->replaces_label);
  gtk_widget_set_visible (ui->replaces_box, FALSE);
  gtk_box_append (GTK_BOX (review), ui->replaces_box);

  list = gtk_list_box_new ();
  gtk_list_box_set_selection_mode (GTK_LIST_BOX (list), GTK_SELECTION_NONE);
  gtk_widget_add_css_class (list, "boxed-list");
  ui->deps_row = ADW_EXPANDER_ROW (adw_expander_row_new ());
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (ui->deps_row), _ ("Dependencies"));
  gtk_list_box_append (GTK_LIST_BOX (list), GTK_WIDGET (ui->deps_row));
  gtk_box_append (GTK_BOX (review), list);

  files_bar = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  widget    = gtk_label_new (_ ("Files"));
  gtk_widget_add_css_class (widget, "heading");
  gtk_label_set_xalign (GTK_LABEL (widget), 0.0);
  gtk_widget_set_hexpand (widget, TRUE);
  gtk_box_append (GTK_BOX (files_bar), widget);
  ui->files = GTK_DROP_DOWN (gtk_drop_down_new (NULL, NULL));
  gtk_widget_set_tooltip_text (GTK_WIDGET (ui->files), _ ("File to Show"));
  g_signal_connect (ui->files, "notify::selected", G_CALLBACK (file_selected), ui);
  gtk_box_append (GTK_BOX (files_bar), GTK_WIDGET (ui->files));
  gtk_box_append (GTK_BOX (review), files_bar);

  ui->buffer = gtk_source_buffer_new (NULL);
  g_object_set_data (G_OBJECT (ui->buffer), "ui", ui);
  gtk_source_buffer_set_highlight_syntax (ui->buffer, TRUE);
  update_scheme (ui);
  g_signal_connect_object (adw_style_manager_get_default (), "notify::dark",
                           G_CALLBACK (dark_changed), ui->buffer, 0);
  ui->view = GTK_SOURCE_VIEW (gtk_source_view_new_with_buffer (ui->buffer));
  g_object_unref (ui->buffer);
  gtk_source_view_set_show_line_numbers (ui->view, TRUE);
  gtk_text_view_set_editable (GTK_TEXT_VIEW (ui->view), FALSE);
  gtk_text_view_set_cursor_visible (GTK_TEXT_VIEW (ui->view), FALSE);
  gtk_text_view_set_monospace (GTK_TEXT_VIEW (ui->view), TRUE);
  gtk_text_view_set_top_margin (GTK_TEXT_VIEW (ui->view), 8);
  gtk_text_view_set_bottom_margin (GTK_TEXT_VIEW (ui->view), 8);
  gtk_text_view_set_right_margin (GTK_TEXT_VIEW (ui->view), 8);
  gtk_accessible_update_property (GTK_ACCESSIBLE (ui->view),
                                  GTK_ACCESSIBLE_PROPERTY_LABEL, _ ("File Contents"), -1);
  scroller = gtk_scrolled_window_new ();
  gtk_scrolled_window_set_child (GTK_SCROLLED_WINDOW (scroller), GTK_WIDGET (ui->view));
  gtk_widget_set_vexpand (scroller, TRUE);
  gtk_widget_set_overflow (scroller, GTK_OVERFLOW_HIDDEN);
  gtk_widget_add_css_class (scroller, "card");
  gtk_widget_add_css_class (scroller, "aur-review-source");
  gtk_box_append (GTK_BOX (review), scroller);

  gtk_stack_add_named (ui->stack, review, "review");
  gtk_stack_set_visible_child_name (ui->stack, "loading");
  adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar), GTK_WIDGET (ui->stack));

  /* the answers */
  bottom = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_margin_start (bottom, 12);
  gtk_widget_set_margin_end (bottom, 12);
  gtk_widget_set_margin_top (bottom, 12);
  gtk_widget_set_margin_bottom (bottom, 12);

  button = gtk_button_new_with_mnemonic (_ ("View on the _AUR"));
  gtk_widget_add_css_class (button, "flat");
  g_signal_connect (button, "clicked", G_CALLBACK (aur_page_clicked), ui);
  gtk_box_append (GTK_BOX (bottom), button);

  widget = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
  gtk_widget_set_hexpand (widget, TRUE);
  gtk_box_append (GTK_BOX (bottom), widget);

  button = gtk_button_new_with_mnemonic (_ ("_Cancel"));
  g_signal_connect (button, "clicked", G_CALLBACK (cancel_clicked), ui);
  gtk_box_append (GTK_BOX (bottom), button);

  ui->build_button = gtk_button_new_with_mnemonic (_ ("_Build and Install"));
  gtk_widget_add_css_class (ui->build_button, "suggested-action");
  gtk_widget_set_sensitive (ui->build_button, FALSE);
  g_signal_connect (ui->build_button, "clicked", G_CALLBACK (build_clicked), ui);
  gtk_box_append (GTK_BOX (bottom), ui->build_button);

  adw_toolbar_view_add_bottom_bar (ADW_TOOLBAR_VIEW (toolbar), bottom);
  adw_dialog_set_child (ui->dialog, toolbar);
  g_signal_connect (ui->dialog, "closed", G_CALLBACK (dialog_closed), ui);

  adw_dialog_present (ui->dialog, parent);

  task = g_task_new (ui->dialog, ui->cancellable, prepared_cb, NULL);
  g_task_set_task_data (task, g_object_ref (entry), g_object_unref);
  g_task_run_in_thread (task, (GTaskThreadFunc) prepare_thread);

  return DEX_FUTURE (dex_ref (ui->promise));
}


/* Automatic updates with "Update AUR Packages Automatically" on: the
 * build files downloaded and recorded as reviewed without showing them.
 * Resolves to TRUE; rejects when they cannot be got, or something blocks
 * building (as the review would show) */
static void
unseen_cb (GObject      *object,
           GAsyncResult *result,
           gpointer      user_data)
{
  DexPromise    *promise           = user_data;
  BzPacmanEntry *entry             = g_task_get_task_data (G_TASK (result));
  g_autoptr (GError) local_error   = NULL;
  Prepared      *prepared          = g_task_propagate_pointer (G_TASK (result), &local_error);

  if (prepared == NULL)
    dex_promise_reject (promise, g_steal_pointer (&local_error));
  else if (prepared->blocker != NULL)
    dex_promise_reject (promise, g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED, "%s", prepared->blocker));
  else
    {
      put_prepared (entry, prepared);
      dex_promise_resolve_boolean (promise, TRUE);
    }
  g_clear_pointer (&prepared, prepared_free);
  dex_unref (promise);
}

DexFuture *
bz_aur_review_accept_unseen (BzPacmanEntry *entry)
{
  DexPromise *promise    = dex_promise_new ();
  g_autoptr (GTask) task = NULL;

  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (entry), NULL);
  task = g_task_new (NULL, NULL, unseen_cb, dex_ref (promise));
  g_task_set_task_data (task, g_object_ref (entry), g_object_unref);
  g_task_run_in_thread (task, (GTaskThreadFunc) prepare_thread);
  return DEX_FUTURE (promise);
}

/* End of bz-aur-review.c */
