/* bz-pacman-entry.c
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

/* A package of pacman's: one of a repository's (core, extra, or a
 * distribution's own) or of the AUR. Its ID is the AppStream ID of the app
 * it is a package of, so an entry group holds it beside the app's Flatpaks,
 * and the install dialog offers each as a source. */

#define G_LOG_DOMAIN  "FLAMINGO-STORE::PACMAN-ENTRY"
#define BAZAAR_MODULE "entry"

#include "config.h"

#include <gio/gdesktopappinfo.h>
#include <glib/gi18n.h>
#include <string.h>

#include "bz-distrobox.h"
#include "bz-github-apps.h"
#include "bz-pacman-entry.h"
#include "bz-serializable.h"
#include "bz-snap.h"

struct _BzPacmanEntry
{
  BzEntry parent_instance;

  char *name;
  char *base;
  char *repo;
  char *version;
  /* an app with a window (Pamac's Software Mode, for the AUR) */
  gboolean gui;
  /* installed from a package file: in no repository and not the AUR's */
  gboolean local;
};

static void
serializable_iface_init (BzSerializableInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (
    BzPacmanEntry,
    bz_pacman_entry,
    BZ_TYPE_ENTRY,
    G_IMPLEMENT_INTERFACE (BZ_TYPE_SERIALIZABLE, serializable_iface_init))

enum
{
  PROP_0,

  PROP_PACMAN_NAME,
  PROP_PACMAN_BASE,
  PROP_PACMAN_REPO,
  PROP_PACMAN_VERSION,

  LAST_PROP
};
static GParamSpec *props[LAST_PROP] = { 0 };

static void
clear_entry (BzPacmanEntry *self)
{
  g_clear_pointer (&self->name, g_free);
  g_clear_pointer (&self->base, g_free);
  g_clear_pointer (&self->repo, g_free);
  g_clear_pointer (&self->version, g_free);
  self->gui   = FALSE;
  self->local = FALSE;
}

static void
bz_pacman_entry_dispose (GObject *object)
{
  BzPacmanEntry *self = BZ_PACMAN_ENTRY (object);

  clear_entry (self);

  G_OBJECT_CLASS (bz_pacman_entry_parent_class)->dispose (object);
}

static void
bz_pacman_entry_get_property (GObject    *object,
                              guint       prop_id,
                              GValue     *value,
                              GParamSpec *pspec)
{
  BzPacmanEntry *self = BZ_PACMAN_ENTRY (object);

  switch (prop_id)
    {
    case PROP_PACMAN_NAME:
      g_value_set_string (value, self->name);
      break;
    case PROP_PACMAN_BASE:
      g_value_set_string (value, self->base);
      break;
    case PROP_PACMAN_REPO:
      g_value_set_string (value, self->repo);
      break;
    case PROP_PACMAN_VERSION:
      g_value_set_string (value, self->version);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
      break;
    }
}

static void
bz_pacman_entry_class_init (BzPacmanEntryClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose      = bz_pacman_entry_dispose;
  object_class->get_property = bz_pacman_entry_get_property;

  props[PROP_PACMAN_NAME] =
      g_param_spec_string (
          "pacman-name",
          NULL, NULL, NULL,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  props[PROP_PACMAN_BASE] =
      g_param_spec_string (
          "pacman-base",
          NULL, NULL, NULL,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  props[PROP_PACMAN_REPO] =
      g_param_spec_string (
          "pacman-repo",
          NULL, NULL, NULL,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  props[PROP_PACMAN_VERSION] =
      g_param_spec_string (
          "pacman-version",
          NULL, NULL, NULL,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (object_class, LAST_PROP, props);
}

static void
bz_pacman_entry_init (BzPacmanEntry *self)
{
}

static void
bz_pacman_entry_real_serialize (BzSerializable  *serializable,
                                GVariantBuilder *builder)
{
  BzPacmanEntry *self = BZ_PACMAN_ENTRY (serializable);

  /* (the cache tells a pacman entry by this key) */
  g_variant_builder_add (builder, "{sv}", "pacman-name", g_variant_new_string (self->name));
  if (self->base != NULL)
    g_variant_builder_add (builder, "{sv}", "pacman-base", g_variant_new_string (self->base));
  if (self->repo != NULL)
    g_variant_builder_add (builder, "{sv}", "pacman-repo", g_variant_new_string (self->repo));
  if (self->version != NULL)
    g_variant_builder_add (builder, "{sv}", "pacman-version", g_variant_new_string (self->version));
  g_variant_builder_add (builder, "{sv}", "pacman-gui", g_variant_new_boolean (self->gui));
  g_variant_builder_add (builder, "{sv}", "pacman-local", g_variant_new_boolean (self->local));

  bz_entry_serialize (BZ_ENTRY (self), builder);
}

static gboolean
bz_pacman_entry_real_deserialize (BzSerializable *serializable,
                                  GVariant       *import,
                                  GError        **error)
{
  BzPacmanEntry *self           = BZ_PACMAN_ENTRY (serializable);
  g_autoptr (GVariantIter) iter = NULL;

  clear_entry (self);

  iter = g_variant_iter_new (import);
  for (;;)
    {
      g_autofree char *key       = NULL;
      g_autoptr (GVariant) value = NULL;

      if (!g_variant_iter_next (iter, "{sv}", &key, &value))
        break;

      if (g_strcmp0 (key, "pacman-name") == 0)
        self->name = g_variant_dup_string (value, NULL);
      else if (g_strcmp0 (key, "pacman-base") == 0)
        self->base = g_variant_dup_string (value, NULL);
      else if (g_strcmp0 (key, "pacman-repo") == 0)
        self->repo = g_variant_dup_string (value, NULL);
      else if (g_strcmp0 (key, "pacman-version") == 0)
        self->version = g_variant_dup_string (value, NULL);
      else if (g_strcmp0 (key, "pacman-gui") == 0)
        self->gui = g_variant_get_boolean (value);
      else if (g_strcmp0 (key, "pacman-local") == 0)
        self->local = g_variant_get_boolean (value);
    }

  return bz_entry_deserialize (BZ_ENTRY (self), import, error);
}

static void
serializable_iface_init (BzSerializableInterface *iface)
{
  iface->serialize   = bz_pacman_entry_real_serialize;
  iface->deserialize = bz_pacman_entry_real_deserialize;
}

char *
bz_pacman_format_unique (const char *repo,
                         const char *name)
{
  return g_strdup_printf ("%s::%s::%s", BZ_PACMAN_UNIQUE_ID_SCOPE, repo, name);
}

/* An entry with only the package's own fields: the backend sets the rest
 * (the ID, title, icon…) from the app's AppStream data */
BzPacmanEntry *
bz_pacman_entry_new (const char *repo,
                     const char *name,
                     const char *base,
                     const char *version)
{
  BzPacmanEntry *self = NULL;

  g_return_val_if_fail (repo != NULL, NULL);
  g_return_val_if_fail (name != NULL, NULL);

  self          = g_object_new (BZ_TYPE_PACMAN_ENTRY, NULL);
  self->repo    = g_strdup (repo);
  self->name    = g_strdup (name);
  self->base    = g_strdup (base != NULL ? base : name);
  self->version = g_strdup (version);

  return self;
}

/* An update of a package that is no app (the kernel, a library, a command):
 * made from the ID the backend gives it,
 * PACMAN-OTHER::REPO::NAME::INSTALLED::NEW[::BASE], not kept in the cache; the
 * updates list shows them together as "Other Updates" */
BzEntry *
bz_pacman_entry_new_other_update (const char *encoded)
{
  g_auto (GStrv) parts       = NULL;
  g_autofree char *unique_id = NULL;
  g_autofree char *versions  = NULL;
  BzPacmanEntry   *self      = NULL;

  g_return_val_if_fail (encoded != NULL, NULL);

  if (!g_str_has_prefix (encoded, BZ_PACMAN_OTHER_UPDATE_PREFIX))
    return NULL;
  /* (an AUR package's has its package base too: its build files' name) */
  parts = g_strsplit (encoded + strlen (BZ_PACMAN_OTHER_UPDATE_PREFIX), "::", 5);
  if (g_strv_length (parts) < 4)
    return NULL;

  self      = bz_pacman_entry_new (parts[0], parts[1], parts[4], parts[3]);
  unique_id = bz_pacman_format_unique (parts[0], parts[1]);
  /* Translators: an update's versions: "6.12.1 → 6.12.2" */
  versions  = g_strdup_printf (_ ("%s → %s"), parts[2], parts[3]);
  g_object_set (self,
                "id", parts[1],
                "unique-id", unique_id,
                "title", parts[1],
                "description", versions,
                "installed", TRUE,
                "kinds", 0,
                NULL);
  g_object_set_data (G_OBJECT (self), BZ_PACMAN_OTHER_UPDATE_KEY, GINT_TO_POINTER (TRUE));
  return BZ_ENTRY (self);
}

gboolean
bz_pacman_entry_is_other_update (BzEntry *entry)
{
  return entry != NULL && g_object_get_data (G_OBJECT (entry), BZ_PACMAN_OTHER_UPDATE_KEY) != NULL;
}

BzEntry *
bz_pacman_entry_new_flamingo_update (const char *encoded)
{
  g_auto (GStrv) parts         = NULL;
  g_autofree char *description = NULL;
  BzPacmanEntry   *self        = NULL;
  guint            count       = 0;

  g_return_val_if_fail (encoded != NULL, NULL);

  if (!g_str_has_prefix (encoded, BZ_PACMAN_FLAMINGO_UPDATE_PREFIX))
    return NULL;
  parts = g_strsplit (encoded + strlen (BZ_PACMAN_FLAMINGO_UPDATE_PREFIX), "::", 3);
  if (g_strv_length (parts) < 3)
    return NULL;
  count = (guint) g_ascii_strtoull (parts[0], NULL, 10);

  self        = bz_pacman_entry_new ("flamingo", "flamingo", NULL, parts[2]);
  /* Translators: Flamingo's update: "12 changes: 1a2b3c4 → 5d6e7f8" */
  description = g_strdup_printf (ngettext ("%u change: %s → %s", "%u changes: %s → %s", count), count, parts[1], parts[2]);
  g_object_set (self,
                "id", "flamingo",
                "unique-id", BZ_PACMAN_FLAMINGO_UPDATE_PREFIX "flamingo",
                "title", "Flamingo",
                "description", description,
                "installed", TRUE,
                "kinds", 0,
                NULL);
  g_object_set_data (G_OBJECT (self), BZ_PACMAN_FLAMINGO_UPDATE_KEY, GINT_TO_POINTER (TRUE));
  return BZ_ENTRY (self);
}

gboolean
bz_pacman_entry_is_flamingo_update (BzEntry *entry)
{
  return entry != NULL && g_object_get_data (G_OBJECT (entry), BZ_PACMAN_FLAMINGO_UPDATE_KEY) != NULL;
}

const char *
bz_pacman_entry_get_name (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), NULL);
  return self->name;
}

const char *
bz_pacman_entry_get_base (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), NULL);
  return self->base;
}

const char *
bz_pacman_entry_get_repo (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), NULL);
  return self->repo;
}

const char *
bz_pacman_entry_get_version (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), NULL);
  return self->version;
}

/* What kind of build an AUR package name says it is: "Git" for
 * firefox-git… NULL for the plain one */
const char *
bz_pacman_variant_label (const char *name)
{
  static const struct
  {
    const char *suffix;
    const char *label;
  } variants[] = {
    { "-git", N_ ("Git") },
    { "-bin", N_ ("Binary") },
    { "-appimage", N_ ("AppImage") },
    { "-nightly", N_ ("Nightly") },
    { "-beta", N_ ("Beta") },
    { "-dev", N_ ("Development") },
  };

  for (guint i = 0; name != NULL && i < G_N_ELEMENTS (variants); i++)
    if (g_str_has_suffix (name, variants[i].suffix))
      return _ (variants[i].label);
  return NULL;
}

/* The package's name without its variant's suffix: firefox-git is firefox */
char *
bz_pacman_strip_variant (const char *name)
{
  static const char *suffixes[] = { "-git", "-bin", "-appimage", "-nightly", "-beta", "-dev", NULL };
  char              *plain      = g_strdup (name);
  gboolean           again      = TRUE;

  /* (some have two: foo-bin-git) */
  while (again)
    {
      again = FALSE;
      for (guint i = 0; suffixes[i] != NULL; i++)
        if (g_str_has_suffix (plain, suffixes[i]) && strlen (plain) > strlen (suffixes[i]))
          {
            plain[strlen (plain) - strlen (suffixes[i])] = '\0';
            again                                        = TRUE;
          }
    }
  return plain;
}

/* "Deadlock Mod Manager" for deadlock-mod-manager: words split at - _ . and
 * capitalised; a short word with no vowel is an initialism (VLC) */
static char *
words_title (const char *raw)
{
  g_auto (GStrv) words = g_regex_split_simple ("[-_.]+", raw, 0, 0);
  GString *out         = g_string_new (NULL);

  for (guint i = 0; words[i] != NULL; i++)
    {
      g_autofree char *word = g_ascii_strdown (words[i], -1);
      gboolean         vowel = strpbrk (word, "aeiouy") != NULL;

      if (*word == '\0')
        continue;
      if (out->len > 0)
        g_string_append_c (out, ' ');
      if (!vowel && strlen (word) <= 4 && g_ascii_isalpha (*word))
        {
          for (char *c = word; *c != '\0'; c++)
            *c = g_ascii_toupper (*c);
          g_string_append (out, word);
        }
      else
        {
          /* (a word already in capitals inside, like macOS, stays) */
          gboolean mixed = FALSE;

          for (const char *c = words[i] + 1; *c != '\0'; c++)
            if (g_ascii_isupper (*c))
              mixed = TRUE;
          if (mixed)
            {
              g_string_append_c (out, g_ascii_toupper (words[i][0]));
              g_string_append (out, words[i] + 1);
            }
          else
            {
              word[0] = g_ascii_toupper (word[0]);
              g_string_append (out, word);
            }
        }
    }
  return g_string_free (out, FALSE);
}

char *
bz_pacman_clean_title (const char *name,
                       const char *url,
                       const char *description)
{
  g_autofree char *plain = bz_pacman_strip_variant (name);
  g_autofree char *words = NULL;
  const char      *label = bz_pacman_variant_label (name);
  const char      *repo  = NULL;
  g_autofree char *rdown = NULL;
  g_autofree char *pdown = g_ascii_strdown (plain, -1);

  /* the project's repository name splits words better (deadlock-modmanager
   * is github.com/…/deadlock-mod-manager), when it is the same name */
  if (url != NULL && strstr (url, "github.com/") != NULL)
    {
      g_auto (GStrv) parts = g_strsplit (strstr (url, "github.com/") + strlen ("github.com/"), "/", 3);

      if (parts[0] != NULL && parts[1] != NULL && *parts[1] != '\0')
        {
          g_autoptr (GString) squashed_repo = NULL;
          g_autoptr (GString) squashed_name = NULL;
          g_autofree char *candidate         = g_strdup (parts[1]);

          if (g_str_has_suffix (candidate, ".git"))
            candidate[strlen (candidate) - 4] = '\0';
          rdown         = g_ascii_strdown (candidate, -1);
          squashed_repo = g_string_new (rdown);
          squashed_name = g_string_new (pdown);
          g_string_replace (squashed_repo, "-", "", 0);
          g_string_replace (squashed_repo, "_", "", 0);
          g_string_replace (squashed_name, "-", "", 0);
          g_string_replace (squashed_name, "_", "", 0);
          if (g_strcmp0 (squashed_repo->str, squashed_name->str) == 0)
            repo = parts[1];
          if (repo != NULL)
            {
              g_autofree char *stripped = bz_pacman_strip_variant (candidate);

              words = words_title (stripped);
            }
        }
    }
  if (words == NULL)
    words = words_title (plain);

  /* (no variant: the plain, -bin and -git builds share one listing, and
   * its source menu tells them apart) */
  (void) label;
  {
    g_autofree char *spelled = bz_pacman_spelled_as (words, description);

    if (spelled != NULL)
      return g_steal_pointer (&spelled);
  }
  return g_steal_pointer (&words);
}

char *
bz_pacman_spelled_as (const char *title,
                      const char *text)
{
  g_autoptr (GString) want = g_string_new (NULL);
  gsize               len  = 0;

  if (title == NULL || text == NULL)
    return NULL;
  for (const char *c = title; *c != '\0'; c++)
    if (g_ascii_isalnum (*c))
      g_string_append_c (want, g_ascii_tolower (*c));
  if (want->len < 2)
    return NULL;
  len = strlen (text);

  /* each place a word starts: the same letters and digits from there, with
   * only spaces, - _ . between them, and a word's end after */
  for (gsize start = 0; start < len; start++)
    {
      gsize i = start, k = 0;

      if (!g_ascii_isalnum (text[start]) || (start > 0 && g_ascii_isalnum (text[start - 1])))
        continue;
      while (i < len && k < want->len)
        {
          if (g_ascii_isalnum (text[i]))
            {
              if (g_ascii_tolower (text[i]) != want->str[k])
                break;
              k++;
            }
          else if (strchr (" -_.", text[i]) == NULL || k == 0)
            break;
          i++;
        }
      if (k == want->len && (i >= len || !g_ascii_isalnum (text[i])))
        {
          g_autofree char *found = g_strndup (text + start, i - start);
          gboolean         caps  = FALSE;

          /* (only capitals add anything: "deadlock mod manager" in a
           * sentence is the same name worse spelled) */
          for (const char *c = found; *c != '\0'; c++)
            if (g_ascii_isupper (*c))
              caps = TRUE;
          if (!caps)
            return NULL;
          /* (the words of the title, in its spelling: "Deadlock-Mod" is
           * still Deadlock Mod) */
          if (strchr (title, ' ') != NULL)
            for (char *c = found; *c != '\0'; c++)
              if (*c == '-' || *c == '_' || *c == '.')
                *c = ' ';
          return g_steal_pointer (&found);
        }
    }
  return NULL;
}

gboolean
bz_pacman_entry_is_gui (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), FALSE);
  return self->gui;
}

void
bz_pacman_entry_set_gui (BzPacmanEntry *self,
                         gboolean       gui)
{
  g_return_if_fail (BZ_IS_PACMAN_ENTRY (self));
  self->gui = gui;
}

gboolean
bz_pacman_entry_is_local (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), FALSE);
  return self->local;
}

void
bz_pacman_entry_set_local (BzPacmanEntry *self,
                           gboolean       local)
{
  g_return_if_fail (BZ_IS_PACMAN_ENTRY (self));
  self->local = local;
}

gboolean
bz_pacman_entry_is_aur (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), FALSE);
  return g_strcmp0 (self->repo, BZ_PACMAN_AUR_REPO) == 0;
}

gboolean
bz_pacman_entry_is_appimage (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), FALSE);
  return g_strcmp0 (self->repo, BZ_PACMAN_APPIMAGE_REPO) == 0;
}

/* An app installed by hand (BZ_PACMAN_DESKTOP_REPO) */
gboolean
bz_pacman_entry_is_desktop (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), FALSE);
  return g_strcmp0 (self->repo, BZ_PACMAN_DESKTOP_REPO) == 0;
}

/* An app installed from a GitHub repository's releases (bz-github-apps.c) */
gboolean
bz_pacman_entry_is_github (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), FALSE);
  return g_strcmp0 (self->repo, "github") == 0;
}

/* A snap (bz-snap.c) */
gboolean
bz_pacman_entry_is_snap (BzPacmanEntry *self)
{
  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), FALSE);
  return g_strcmp0 (self->repo, BZ_PACMAN_SNAP_REPO) == 0;
}

char *
bz_appimage_dir (void)
{
  return g_build_filename (g_get_home_dir (), "Applications", NULL);
}

/* Opens the app the installed package brings: its desktop file, which
 * pacman -Qlq lists */
gboolean
bz_pacman_entry_launch (BzPacmanEntry *self,
                        GError       **error)
{
  const char *argv[]                 = { "pacman", "-Qlq", NULL, NULL };
  g_autofree char *package           = NULL;
  g_autofree char *output            = NULL;
  g_auto (GStrv) files               = NULL;
  g_autoptr (GSubprocess) subprocess = NULL;

  g_return_val_if_fail (BZ_IS_PACMAN_ENTRY (self), FALSE);

  /* (installed by hand: its menu entry) */
  if (bz_pacman_entry_is_desktop (self))
    {
      g_autofree char *desktop_id   = g_strconcat (self->name, ".desktop", NULL);
      g_autoptr (GDesktopAppInfo) info = g_desktop_app_info_new (desktop_id);

      if (info == NULL)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("%s is no longer in the menu"), self->name);
          return FALSE;
        }
      return g_app_info_launch (G_APP_INFO (info), NULL, NULL, error);
    }

  /* (a snap: the menu entry snapd made for it, else snap run) */
  if (bz_pacman_entry_is_snap (self))
    {
      g_autofree char *desktop         = bz_snap_desktop_file (self->name);
      g_autoptr (GDesktopAppInfo) info = desktop != NULL ? g_desktop_app_info_new_from_filename (desktop) : NULL;
      const char *run[]                = { "snap", "run", self->name, NULL };

      if (info != NULL)
        return g_app_info_launch (G_APP_INFO (info), NULL, NULL, error);
      return g_spawn_async (g_get_home_dir (), (char **) run, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, error);
    }

  /* (an AppImage: the file itself) */
  if (bz_pacman_entry_is_appimage (self))
    {
      g_autofree char *dir  = bz_appimage_dir ();
      g_autofree char *path = g_build_filename (dir, self->name, NULL);
      const char *run[]     = { path, NULL };

      return g_spawn_async (g_get_home_dir (), (char **) run, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, error);
    }

  /* (installed from a GitHub repository: what it installed opens; a
   * system package of it, its package's app, as below) */
  if (bz_pacman_entry_is_github (self))
    {
      g_autoptr (BzGithubApp) app = bz_github_apps_find (self->name);

      if (app == NULL)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("%s is not installed"), self->name);
          return FALSE;
        }
      if (app->kind != BZ_GITHUB_KIND_NATIVE || app->installed == NULL)
        return bz_github_launch (app, error);
      package = g_strdup (app->installed);
      argv[2] = package;
    }
  else
    argv[2] = self->name;

  /* (another system's AUR package: in the Arch container, its app the menu
   * entry distrobox-export made, AUR Support in a Container) */
  if (bz_pacman_entry_is_aur (self) && !bz_pacman_entry_is_local (self) && !bz_pacman_entry_is_github (self) &&
      bz_distrobox_aur_wanted ())
    {
      if (!bz_distrobox_run (BZ_BOX_ARCH, argv, &output, NULL, error))
        return FALSE;
      files = g_strsplit (output != NULL ? output : "", "\n", -1);
      for (guint i = 0; files[i] != NULL; i++)
        {
          g_autofree char *base  = NULL;
          g_autofree char *named = NULL;
          g_autofree char *host  = NULL;
          g_autoptr (GDesktopAppInfo) info = NULL;

          g_strstrip (files[i]);
          if (!g_str_has_prefix (files[i], "/usr/share/applications/") || !g_str_has_suffix (files[i], ".desktop"))
            continue;
          base  = g_path_get_basename (files[i]);
          named = g_strdup_printf ("%s-%s", bz_distrobox_name (BZ_BOX_ARCH), base);
          host  = g_build_filename (g_get_user_data_dir (), "applications", named, NULL);
          info  = g_desktop_app_info_new_from_filename (host);
          if (info != NULL && !g_desktop_app_info_get_nodisplay (info))
            return g_app_info_launch (G_APP_INFO (info), NULL, NULL, error);
        }
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("%s has no app to open"), self->name);
      return FALSE;
    }
  subprocess = g_subprocess_newv (argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, error);
  if (subprocess == NULL ||
      !g_subprocess_communicate_utf8 (subprocess, NULL, NULL, &output, NULL, error))
    return FALSE;

  files = g_strsplit (output != NULL ? output : "", "\n", -1);
  for (guint i = 0; files[i] != NULL; i++)
    {
      g_autoptr (GDesktopAppInfo) info = NULL;

      if (!g_str_has_prefix (files[i], "/usr/share/applications/") ||
          !g_str_has_suffix (files[i], ".desktop"))
        continue;

      info = g_desktop_app_info_new_from_filename (files[i]);
      if (info == NULL || g_desktop_app_info_get_nodisplay (info))
        continue;

      return g_app_info_launch (G_APP_INFO (info), NULL, NULL, error);
    }

  g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
               _ ("%s has no app to open"), self->name);
  return FALSE;
}


static gboolean
prefer_flatpak (void)
{
  static GSettings *settings = NULL;

  if (settings == NULL)
    {
      GSettingsSchemaSource *source      = g_settings_schema_source_get_default ();
      g_autoptr (GSettingsSchema) schema = NULL;

      schema = source != NULL ? g_settings_schema_source_lookup (source, APPLICATION_ID, TRUE) : NULL;
      if (schema == NULL || !g_settings_schema_has_key (schema, "prefer-flatpak"))
        return TRUE;
      settings = g_settings_new (APPLICATION_ID);
    }
  return g_settings_get_boolean (settings, "prefer-flatpak");
}

int
bz_source_rank (BzEntry *entry)
{
  const char *name = NULL;
  int         rank = 0;

  if (!BZ_IS_PACMAN_ENTRY (entry))
    return prefer_flatpak () ? 0 : 7;
  /* (a snap, which Snap Support adds: after the system's and the AUR's,
   * before a -git build) */
  if (bz_pacman_entry_is_snap (BZ_PACMAN_ENTRY (entry)))
    return 6;
  if (!bz_pacman_entry_is_aur (BZ_PACMAN_ENTRY (entry)))
    return 1;
  name = bz_pacman_entry_get_name (BZ_PACMAN_ENTRY (entry));
  if (g_str_has_suffix (name, "-bin"))
    rank = 2;
  else if (g_str_has_suffix (name, "-git"))
    rank = 8;
  else if (g_str_has_suffix (name, "-appimage"))
    rank = 4;
  else if (bz_pacman_variant_label (name) != NULL)
    rank = 5;
  else
    rank = 3;
  return rank;
}

/* End of bz-pacman-entry.c */
