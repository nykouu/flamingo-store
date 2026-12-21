/* bz-github-apps.c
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
 * Apps from a GitHub repository's releases, as Obtainium has them: the
 * newest release's files this computer can use, by kind (an AppImage, a
 * Flatpak bundle, this system's own package, an archive with a program in
 * it), one installed and then followed: a newer release's file of the same
 * kind and name (its version aside) is its update.
 *
 * The tracked apps are a JSON file in $XDG_DATA_HOME/flamingo-store. What
 * they install goes where the same kind goes otherwise: AppImages in
 * ~/Applications with Flamingo Files' menu entry (teku-*.desktop), the
 * Flatpak for the user, the package with the system's package manager
 * (asking for the password), an archive in a folder of ~/Applications with
 * a menu entry of its own.
 */

#include "config.h"

#include <errno.h>
#include <flatpak.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <sys/utsname.h>

#include "bz-github-apps.h"

/* ------------------------------------------------------------------ */
/* kinds */

static const char *kind_names[] = { "none", "appimage", "flatpak", "native", "archive" };

const char *
bz_github_kind_to_string (BzGithubKind kind)
{
  return kind < G_N_ELEMENTS (kind_names) ? kind_names[kind] : "none";
}

BzGithubKind
bz_github_kind_from_string (const char *kind)
{
  for (guint i = 0; kind != NULL && i < G_N_ELEMENTS (kind_names); i++)
    if (g_strcmp0 (kind, kind_names[i]) == 0)
      return i;
  return BZ_GITHUB_KIND_NONE;
}

const char *
bz_github_kind_label (BzGithubKind kind)
{
  switch (kind)
    {
    case BZ_GITHUB_KIND_APPIMAGE:
      return _ ("AppImage");
    case BZ_GITHUB_KIND_FLATPAK:
      return _ ("Flatpak Bundle");
    case BZ_GITHUB_KIND_NATIVE:
      return _ ("System Package");
    case BZ_GITHUB_KIND_ARCHIVE:
      return _ ("Archive");
    case BZ_GITHUB_KIND_NONE:
    default:
      return _ ("Other");
    }
}

/* ------------------------------------------------------------------ */
/* the types */

void
bz_github_asset_free (BzGithubAsset *asset)
{
  if (asset == NULL)
    return;
  g_free (asset->name);
  g_free (asset->url);
  g_free (asset->sha256);
  g_free (asset);
}

void
bz_github_release_free (BzGithubRelease *release)
{
  if (release == NULL)
    return;
  g_free (release->owner);
  g_free (release->repo);
  g_free (release->tag);
  g_free (release->name);
  g_clear_pointer (&release->assets, g_ptr_array_unref);
  g_free (release->description);
  g_free (release->html_url);
  g_free (release->avatar_url);
  g_free (release);
}

void
bz_github_app_free (BzGithubApp *app)
{
  if (app == NULL)
    return;
  g_free (app->owner);
  g_free (app->repo);
  g_free (app->pattern);
  g_free (app->tag);
  g_free (app->title);
  g_free (app->description);
  g_free (app->html_url);
  g_free (app->icon);
  g_free (app->installed);
  g_free (app->menu);
  g_free (app);
}

BzGithubApp *
bz_github_app_copy (const BzGithubApp *app)
{
  BzGithubApp *copy = g_new0 (BzGithubApp, 1);

  copy->owner       = g_strdup (app->owner);
  copy->repo        = g_strdup (app->repo);
  copy->kind        = app->kind;
  copy->pattern     = g_strdup (app->pattern);
  copy->prerelease  = app->prerelease;
  copy->tag         = g_strdup (app->tag);
  copy->title       = g_strdup (app->title);
  copy->description = g_strdup (app->description);
  copy->html_url    = g_strdup (app->html_url);
  copy->icon        = g_strdup (app->icon);
  copy->installed   = g_strdup (app->installed);
  copy->menu        = g_strdup (app->menu);
  return copy;
}

/* "owner/repo", lower-case (GitHub's names are not case-sensitive) */
char *
bz_github_app_key (const BzGithubApp *app)
{
  g_autofree char *key = g_strdup_printf ("%s/%s", app->owner, app->repo);

  return g_ascii_strdown (key, -1);
}

/* ------------------------------------------------------------------ */
/* the repository's address */

static gboolean
good_name (const char *s)
{
  if (s == NULL || *s == '\0' || strlen (s) > 100 || g_strcmp0 (s, ".") == 0 || g_strcmp0 (s, "..") == 0)
    return FALSE;
  for (const char *c = s; *c != '\0'; c++)
    if (!g_ascii_isalnum (*c) && *c != '-' && *c != '_' && *c != '.')
      return FALSE;
  return TRUE;
}

/* "owner/repo", "github.com/owner/repo", "https://github.com/owner/repo
 * [/releases…][.git]" */
gboolean
bz_github_parse_repo (const char *input,
                      char      **owner,
                      char      **repo)
{
  g_autofree char *s   = g_strstrip (g_strdup (input != NULL ? input : ""));
  const char      *at  = s;
  g_auto (GStrv) parts = NULL;

  /* (an address: GitHub's, any other host refused; else a bare owner/repo) */
  if (g_ascii_strncasecmp (at, "https://", 8) == 0)
    at += 8;
  else if (g_ascii_strncasecmp (at, "http://", 7) == 0)
    at += 7;
  if (g_ascii_strncasecmp (at, "www.", 4) == 0)
    at += 4;
  if (g_ascii_strncasecmp (at, "github.com/", 11) == 0)
    at += 11;
  else if (at != s || strchr (s, ':') != NULL)
    return FALSE;
  parts = g_strsplit (at, "/", 3);
  if (g_strv_length (parts) < 2)
    return FALSE;
  if (g_str_has_suffix (parts[1], ".git"))
    parts[1][strlen (parts[1]) - 4] = '\0';
  {
    char *hash = strpbrk (parts[1], "#?");

    if (hash != NULL)
      *hash = '\0';
  }
  if (!good_name (parts[0]) || !good_name (parts[1]))
    return FALSE;
  *owner = g_strdup (parts[0]);
  *repo  = g_strdup (parts[1]);
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* which files */

static gboolean
has_word (const char *lower,
          const char *word)
{
  /* (a word: not inside another, so "win" is not in "darwin" nor "winamp") */
  gsize n = strlen (word);

  for (const char *at = strstr (lower, word); at != NULL; at = strstr (at + 1, word))
    {
      gboolean before = at == lower || !g_ascii_isalnum (at[-1]);
      gboolean after  = !g_ascii_isalpha (at[n]);

      if (before && after)
        return TRUE;
    }
  return FALSE;
}

static gboolean
ends_with (const char *lower,
           const char *suffix)
{
  return g_str_has_suffix (lower, suffix);
}

/* The machine's names in file names */
static const char *const *
machine_words (const char *machine)
{
  static const char *x86_64[]  = { "x86_64", "x86-64", "amd64", "x64", "linux64", NULL };
  static const char *aarch64[] = { "aarch64", "arm64", NULL };
  static const char *i686[]    = { "i686", "i386", "x86", "ia32", NULL };
  static const char *arm[]     = { "armhf", "armv7", "armv7l", "arm", NULL };

  if (g_strcmp0 (machine, "aarch64") == 0)
    return aarch64;
  if (machine != NULL && (g_str_has_prefix (machine, "i") && g_str_has_suffix (machine, "86")))
    return i686;
  if (machine != NULL && g_str_has_prefix (machine, "arm"))
    return arm;
  return x86_64;
}

/* The kind of a release's file, for this system (@native: "pacman",
 * "apt", "dnf", "zypper" or NULL; @machine: uname's, NULL for this one's):
 * NONE for what this computer can't use (another system's, another
 * processor's, checksums, signatures) */
BzGithubKind
bz_github_classify (const char *name,
                    const char *native,
                    const char *machine)
{
  static const char *skip_suffix[] = {
    ".sha1", ".sha256", ".sha512", ".sha256sum", ".sha512sum", ".md5", ".sig", ".asc", ".minisig", ".pem",
    ".cert", ".zsync", ".blockmap", ".sbom", ".spdx", ".json", ".txt", ".yml", ".yaml", ".exe", ".msi",
    ".msix", ".appx", ".dmg", ".pkg", ".apk", ".aab", ".ipa", ".snap", ".src.rpm", ".nupkg", ".whl", NULL
  };
  static const char *other_os[] = { "windows", "win", "win32", "win64", "macos", "mac", "darwin", "osx",
                                    "freebsd", "openbsd", "netbsd", "android", "ios", "solaris", NULL };
  static const char *all_machines[] = { "x86_64", "x86-64", "amd64", "x64", "linux64", "aarch64", "arm64",
                                        "i686", "i386", "x86", "ia32", "armhf", "armv7", "armv7l", "arm",
                                        "ppc64le", "ppc64", "s390x", "riscv64", "loong64", "mips64", NULL };
  struct utsname       u;
  g_autofree char     *lower = NULL;
  const char *const   *mine  = NULL;
  gboolean             names_mine = FALSE, names_other = FALSE;
  BzGithubKind         kind       = BZ_GITHUB_KIND_NONE;

  if (name == NULL || *name == '\0')
    return BZ_GITHUB_KIND_NONE;
  if (machine == NULL && uname (&u) == 0)
    machine = u.machine;
  lower = g_ascii_strdown (name, -1);
  for (guint i = 0; skip_suffix[i] != NULL; i++)
    if (ends_with (lower, skip_suffix[i]))
      return BZ_GITHUB_KIND_NONE;
  if (strstr (lower, "source") != NULL || has_word (lower, "src") || has_word (lower, "debug") || has_word (lower, "dbgsym") ||
      has_word (lower, "web") || has_word (lower, "wasm"))
    return BZ_GITHUB_KIND_NONE;

  /* (another processor's: named for one, and not for this one) */
  mine = machine_words (machine);
  for (guint i = 0; all_machines[i] != NULL; i++)
    if (has_word (lower, all_machines[i]))
      {
        if (g_strv_contains (mine, all_machines[i]))
          names_mine = TRUE;
        else
          names_other = TRUE;
      }
  if (names_other && !names_mine)
    return BZ_GITHUB_KIND_NONE;

  if (ends_with (lower, ".appimage"))
    kind = BZ_GITHUB_KIND_APPIMAGE;
  else if (ends_with (lower, ".flatpak"))
    kind = BZ_GITHUB_KIND_FLATPAK;
  else if (ends_with (lower, ".pkg.tar.zst") || ends_with (lower, ".pkg.tar.xz"))
    kind = g_strcmp0 (native, "pacman") == 0 ? BZ_GITHUB_KIND_NATIVE : BZ_GITHUB_KIND_NONE;
  else if (ends_with (lower, ".deb"))
    kind = g_strcmp0 (native, "apt") == 0 ? BZ_GITHUB_KIND_NATIVE : BZ_GITHUB_KIND_NONE;
  else if (ends_with (lower, ".rpm"))
    kind = (g_strcmp0 (native, "dnf") == 0 || g_strcmp0 (native, "zypper") == 0) ? BZ_GITHUB_KIND_NATIVE : BZ_GITHUB_KIND_NONE;
  else if (ends_with (lower, ".tar.gz") || ends_with (lower, ".tgz") || ends_with (lower, ".tar.xz") ||
           ends_with (lower, ".txz") || ends_with (lower, ".tar.bz2") || ends_with (lower, ".tar.zst") ||
           ends_with (lower, ".zip"))
    {
      /* (an archive says it is for Linux, or for no other system) */
      for (guint i = 0; other_os[i] != NULL; i++)
        if (has_word (lower, other_os[i]))
          return BZ_GITHUB_KIND_NONE;
      /* (musl's builds run here too, but glibc's are what most want) */
      kind = BZ_GITHUB_KIND_ARCHIVE;
    }
  return kind;
}

/* The file's name with its version a '*': what the next release's file of
 * the same kind is called ("Kaint-*-x86_64.AppImage" from
 * Kaint-1.3.1-x86_64.AppImage, tag v1.3.1) */
char *
bz_github_pattern (const char *name,
                   const char *tag)
{
  g_autofree char *version = NULL;
  g_autoptr (GString) out  = g_string_new (name);
  g_autoptr (GRegex) digits = NULL;

  if (tag != NULL)
    version = g_strdup (g_ascii_isdigit (tag[0]) ? tag : tag + strcspn (tag, "0123456789"));
  /* (the tag's version where it stands alone: not inside another number) */
  if (version != NULL && *version != '\0')
    {
      g_autofree char *quoted = g_regex_escape_string (version, -1);
      g_autofree char *expr   = g_strdup_printf ("(?<![0-9.])%s(?![0-9])", quoted);
      g_autoptr (GRegex) own  = g_regex_new (expr, 0, 0, NULL);

      if (own != NULL && g_regex_match (own, name, 0, NULL))
        return g_regex_replace_literal (own, name, -1, 0, "*", 0, NULL);
    }
  /* (no tag in it: every dotted number, as versions are) */
  digits = g_regex_new ("(?<![0-9.])[0-9]+(\\.[0-9]+)+([-.+~]?(rc|beta|alpha|pre)[.]?[0-9]*)?(?![0-9])", 0, 0, NULL);
  return g_regex_replace_literal (digits, name, -1, 0, "*", 0, NULL);
}

/* ------------------------------------------------------------------ */
/* the release */

/* From the API's answers for the repository and its releases: the newest
 * release (not a draft; a prerelease only when asked) with a file this
 * computer can use */
BzGithubRelease *
bz_github_release_from_json (const char *repo_json,
                             const char *releases_json,
                             const char *owner,
                             const char *repo,
                             gboolean    prerelease,
                             const char *native,
                             const char *machine,
                             GError    **error)
{
  g_autoptr (JsonParser) repo_p = json_parser_new ();
  g_autoptr (JsonParser) rel_p  = json_parser_new ();
  g_autoptr (BzGithubRelease) out = NULL;
  JsonNode   *root               = NULL;
  JsonArray  *releases           = NULL;
  gboolean    any                = FALSE;

  if (!json_parser_load_from_data (rel_p, releases_json, -1, error))
    return NULL;
  root = json_parser_get_root (rel_p);
  if (root == NULL || !JSON_NODE_HOLDS_ARRAY (root))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, _ ("GitHub’s answer could not be read"));
      return NULL;
    }
  releases = json_node_get_array (root);

  out           = g_new0 (BzGithubRelease, 1);
  out->owner    = g_strdup (owner);
  out->repo     = g_strdup (repo);
  out->assets   = g_ptr_array_new_with_free_func ((GDestroyNotify) bz_github_asset_free);
  if (repo_json != NULL && json_parser_load_from_data (repo_p, repo_json, -1, NULL) &&
      JSON_NODE_HOLDS_OBJECT (json_parser_get_root (repo_p)))
    {
      JsonObject *r = json_node_get_object (json_parser_get_root (repo_p));

      out->description = g_strdup (json_object_get_string_member_with_default (r, "description", NULL));
      out->html_url    = g_strdup (json_object_get_string_member_with_default (r, "html_url", NULL));
      /* (its own capitals) */
      if (json_object_has_member (r, "name"))
        g_set_str (&out->repo, json_object_get_string_member_with_default (r, "name", repo));
      if (json_object_has_member (r, "owner") && JSON_NODE_HOLDS_OBJECT (json_object_get_member (r, "owner")))
        {
          JsonObject *o = json_object_get_object_member (r, "owner");

          out->avatar_url = g_strdup (json_object_get_string_member_with_default (o, "avatar_url", NULL));
          g_set_str (&out->owner, json_object_get_string_member_with_default (o, "login", owner));
        }
    }
  if (out->html_url == NULL)
    out->html_url = g_strdup_printf ("https://github.com/%s/%s", owner, repo);

  /* (the API lists the newest first) */
  for (guint r = 0; r < json_array_get_length (releases); r++)
    {
      JsonObject *release = json_array_get_object_element (releases, r);
      JsonArray  *assets  = NULL;
      gboolean    pre     = FALSE;

      if (release == NULL || json_object_get_boolean_member_with_default (release, "draft", FALSE))
        continue;
      any = TRUE;
      pre = json_object_get_boolean_member_with_default (release, "prerelease", FALSE);
      if (pre && !prerelease)
        continue;
      if (!json_object_has_member (release, "assets"))
        continue;
      assets = json_object_get_array_member (release, "assets");
      for (guint i = 0; assets != NULL && i < json_array_get_length (assets); i++)
        {
          JsonObject *a     = json_array_get_object_element (assets, i);
          const char *aname = json_object_get_string_member_with_default (a, "name", NULL);
          const char *url   = json_object_get_string_member_with_default (a, "browser_download_url", NULL);
          const char *dig   = json_object_get_string_member_with_default (a, "digest", NULL);
          BzGithubKind kind = bz_github_classify (aname, native, machine);
          BzGithubAsset *asset = NULL;

          if (kind == BZ_GITHUB_KIND_NONE || url == NULL || !g_str_has_prefix (url, "https://") ||
              strchr (aname, '/') != NULL || aname[0] == '.')
            continue;
          asset       = g_new0 (BzGithubAsset, 1);
          asset->name = g_strdup (aname);
          asset->url  = g_strdup (url);
          asset->size = json_object_get_int_member_with_default (a, "size", 0);
          asset->kind = kind;
          if (dig != NULL && g_str_has_prefix (dig, "sha256:") && strlen (dig) == 7 + 64)
            asset->sha256 = g_ascii_strdown (dig + 7, -1);
          g_ptr_array_add (out->assets, asset);
        }
      if (out->assets->len > 0)
        {
          out->tag        = g_strdup (json_object_get_string_member_with_default (release, "tag_name", ""));
          out->name       = g_strdup (json_object_get_string_member_with_default (release, "name", out->tag));
          out->prerelease = pre;
          if (out->name == NULL || *out->name == '\0')
            g_set_str (&out->name, out->tag);
          return g_steal_pointer (&out);
        }
    }
  if (!any)
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("This repository has no releases"));
  else
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                 _ ("This repository’s releases have nothing that runs on this computer"));
  return NULL;
}

static char *
get_text (SoupSession  *session,
          const char   *url,
          GCancellable *cancellable,
          GError      **error)
{
  g_autoptr (SoupMessage) message = soup_message_new (SOUP_METHOD_GET, url);
  g_autoptr (GBytes) body         = NULL;
  guint status                    = 0;

  soup_message_headers_replace (soup_message_get_request_headers (message), "Accept", "application/vnd.github+json");
  body = soup_session_send_and_read (session, message, cancellable, error);
  if (body == NULL)
    return NULL;
  status = soup_message_get_status (message);
  if (status == 404)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("There is no such repository on GitHub"));
      return NULL;
    }
  if (status == 403 || status == 429)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_BUSY,
                   _ ("GitHub is not answering this computer for now (it answers 60 times an hour): try again later"));
      return NULL;
    }
  if (!SOUP_STATUS_IS_SUCCESSFUL (status))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("GitHub answered %u"), status);
      return NULL;
    }
  return g_strndup (g_bytes_get_data (body, NULL), g_bytes_get_size (body));
}

/* The newest release of @owner/@repo with files this computer can use */
BzGithubRelease *
bz_github_fetch (SoupSession  *session,
                 const char   *owner,
                 const char   *repo,
                 gboolean      prerelease,
                 const char   *native,
                 GCancellable *cancellable,
                 GError      **error)
{
  g_autofree char *repo_url = g_strdup_printf ("https://api.github.com/repos/%s/%s", owner, repo);
  g_autofree char *rel_url  = g_strdup_printf ("https://api.github.com/repos/%s/%s/releases?per_page=20", owner, repo);
  g_autofree char *repo_json = NULL;
  g_autofree char *rel_json  = NULL;

  repo_json = get_text (session, repo_url, cancellable, error);
  if (repo_json == NULL)
    return NULL;
  rel_json = get_text (session, rel_url, cancellable, error);
  if (rel_json == NULL)
    return NULL;
  return bz_github_release_from_json (repo_json, rel_json, owner, repo, prerelease, native, NULL, error);
}

/* The new release's file for a tracked app: of its kind, named as its
 * pattern says (the only one of its kind when none is) */
BzGithubAsset *
bz_github_release_match (const BzGithubRelease *release,
                         const BzGithubApp     *app)
{
  BzGithubAsset *only = NULL;
  guint          n    = 0;

  for (guint i = 0; release != NULL && i < release->assets->len; i++)
    {
      BzGithubAsset *a = g_ptr_array_index (release->assets, i);

      if (a->kind != app->kind)
        continue;
      if (app->pattern != NULL && g_pattern_match_simple (app->pattern, a->name))
        return a;
      only = a, n++;
    }
  return n == 1 ? only : NULL;
}

/* ------------------------------------------------------------------ */
/* the tracked apps */

static GMutex store_mutex;

static char *
store_path (void)
{
  return g_build_filename (g_get_user_data_dir (), "flamingo-store", "github-apps.json", NULL);
}

static char *
dup_member (JsonObject *o,
            const char *name)
{
  const char *v = json_object_get_string_member_with_default (o, name, NULL);

  return v != NULL && *v != '\0' ? g_strdup (v) : NULL;
}

static GPtrArray *
load_locked (void)
{
  g_autofree char *path         = store_path ();
  g_autoptr (JsonParser) parser = json_parser_new ();
  GPtrArray *apps               = g_ptr_array_new_with_free_func ((GDestroyNotify) bz_github_app_free);
  JsonNode  *root               = NULL;
  JsonArray *list               = NULL;

  if (!json_parser_load_from_file (parser, path, NULL))
    return apps;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root) ||
      !json_object_has_member (json_node_get_object (root), "apps"))
    return apps;
  list = json_object_get_array_member (json_node_get_object (root), "apps");
  for (guint i = 0; list != NULL && i < json_array_get_length (list); i++)
    {
      JsonObject  *o   = json_array_get_object_element (list, i);
      BzGithubApp *app = NULL;

      if (o == NULL)
        continue;
      app              = g_new0 (BzGithubApp, 1);
      app->owner       = dup_member (o, "owner");
      app->repo        = dup_member (o, "repo");
      app->kind        = bz_github_kind_from_string (json_object_get_string_member_with_default (o, "kind", NULL));
      app->pattern     = dup_member (o, "pattern");
      app->prerelease  = json_object_get_boolean_member_with_default (o, "prerelease", FALSE);
      app->tag         = dup_member (o, "tag");
      app->title       = dup_member (o, "title");
      app->description = dup_member (o, "description");
      app->html_url    = dup_member (o, "url");
      app->icon        = dup_member (o, "icon");
      app->installed   = dup_member (o, "installed");
      app->menu        = dup_member (o, "menu");
      if (!good_name (app->owner) || !good_name (app->repo) || app->kind == BZ_GITHUB_KIND_NONE)
        {
          bz_github_app_free (app);
          continue;
        }
      g_ptr_array_add (apps, app);
    }
  return apps;
}

GPtrArray *
bz_github_apps_load (void)
{
  GPtrArray *apps = NULL;

  g_mutex_lock (&store_mutex);
  apps = load_locked ();
  g_mutex_unlock (&store_mutex);
  return apps;
}

static gboolean
save_locked (GPtrArray *apps,
             GError   **error)
{
  g_autofree char *path           = store_path ();
  g_autofree char *dir            = g_path_get_dirname (path);
  g_autoptr (JsonBuilder) builder = json_builder_new ();
  g_autoptr (JsonGenerator) gen   = json_generator_new ();
  g_autoptr (JsonNode) root       = NULL;
  g_autofree char *text           = NULL;

#define STR(k, v)                               \
  G_STMT_START                                  \
  {                                             \
    if ((v) != NULL)                            \
      {                                         \
        json_builder_set_member_name (builder, k); \
        json_builder_add_string_value (builder, v); \
      }                                         \
  }                                             \
  G_STMT_END
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "apps");
  json_builder_begin_array (builder);
  for (guint i = 0; i < apps->len; i++)
    {
      BzGithubApp *app = g_ptr_array_index (apps, i);

      json_builder_begin_object (builder);
      STR ("owner", app->owner);
      STR ("repo", app->repo);
      STR ("kind", bz_github_kind_to_string (app->kind));
      STR ("pattern", app->pattern);
      json_builder_set_member_name (builder, "prerelease");
      json_builder_add_boolean_value (builder, app->prerelease);
      STR ("tag", app->tag);
      STR ("title", app->title);
      STR ("description", app->description);
      STR ("url", app->html_url);
      STR ("icon", app->icon);
      STR ("installed", app->installed);
      STR ("menu", app->menu);
      json_builder_end_object (builder);
    }
  json_builder_end_array (builder);
  json_builder_end_object (builder);
#undef STR
  root = json_builder_get_root (builder);
  json_generator_set_root (gen, root);
  json_generator_set_pretty (gen, TRUE);
  text = json_generator_to_data (gen, NULL);
  if (g_mkdir_with_parents (dir, 0755) != 0)
    {
      int err = errno;

      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (err), "%s: %s", dir, g_strerror (err));
      return FALSE;
    }
  return g_file_set_contents (path, text, -1, error);
}

gboolean
bz_github_apps_save (GPtrArray *apps,
                     GError   **error)
{
  gboolean ok = FALSE;

  g_mutex_lock (&store_mutex);
  ok = save_locked (apps, error);
  g_mutex_unlock (&store_mutex);
  return ok;
}

/* Adds or replaces the tracked app (by its owner/repo) */
gboolean
bz_github_apps_put (const BzGithubApp *app,
                    GError           **error)
{
  g_autoptr (GPtrArray) apps = NULL;
  g_autofree char *key       = bz_github_app_key (app);
  gboolean         ok        = FALSE;
  gboolean         put       = FALSE;

  g_mutex_lock (&store_mutex);
  apps = load_locked ();
  for (guint i = 0; i < apps->len && !put; i++)
    {
      g_autofree char *k = bz_github_app_key (g_ptr_array_index (apps, i));

      if (g_strcmp0 (k, key) == 0)
        {
          /* (in its place in the list) */
          bz_github_app_free (g_ptr_array_index (apps, i));
          apps->pdata[i] = bz_github_app_copy (app);
          put = TRUE;
        }
    }
  if (!put)
    g_ptr_array_add (apps, bz_github_app_copy (app));
  ok = save_locked (apps, error);
  g_mutex_unlock (&store_mutex);
  return ok;
}

gboolean
bz_github_apps_drop (const char *key,
                     GError    **error)
{
  g_autoptr (GPtrArray) apps = NULL;
  gboolean ok                = FALSE;

  g_mutex_lock (&store_mutex);
  apps = load_locked ();
  for (guint i = apps->len; i > 0; i--)
    {
      g_autofree char *k = bz_github_app_key (g_ptr_array_index (apps, i - 1));

      if (g_strcmp0 (k, key) == 0)
        g_ptr_array_remove_index (apps, i - 1);
    }
  ok = save_locked (apps, error);
  g_mutex_unlock (&store_mutex);
  return ok;
}

BzGithubApp *
bz_github_apps_find (const char *key)
{
  g_autoptr (GPtrArray) apps = bz_github_apps_load ();
  g_autofree char *want      = g_ascii_strdown (key, -1);

  for (guint i = 0; i < apps->len; i++)
    {
      g_autofree char *k = bz_github_app_key (g_ptr_array_index (apps, i));

      if (g_strcmp0 (k, want) == 0)
        return bz_github_app_copy (g_ptr_array_index (apps, i));
    }
  return NULL;
}

/* ------------------------------------------------------------------ */
/* downloading */

typedef struct
{
  BzGithubProgress progress;
  gpointer         user_data;
  double           base;
  double           span;
  int              last;
} Progress;

static void
tell (Progress   *pr,
      double      fraction,
      const char *status)
{
  int at = (int) (fraction * 100);

  if (pr->progress == NULL)
    return;
  /* (each whole percent once) */
  if (status == NULL && at == pr->last)
    return;
  pr->last = at;
  pr->progress (pr->base + pr->span * CLAMP (fraction, 0.0, 1.0), status, pr->user_data);
}

/* The file, into the cache, its checksum checked: its path there */
static char *
download (SoupSession         *session,
          const BzGithubAsset *asset,
          Progress            *pr,
          GCancellable        *cancellable,
          GError             **error)
{
  g_autofree char *dir             = g_build_filename (g_get_user_cache_dir (), "flamingo-store", "github", NULL);
  g_autofree char *path            = g_build_filename (dir, asset->name, NULL);
  g_autofree char *part            = g_strconcat (path, ".part", NULL);
  g_autoptr (GFile) part_file      = g_file_new_for_path (part);
  g_autoptr (SoupMessage) message  = NULL;
  g_autoptr (GInputStream) stream  = NULL;
  g_autoptr (GFileOutputStream) out = NULL;
  g_autoptr (GChecksum) sum        = g_checksum_new (G_CHECKSUM_SHA256);
  guint64 total                    = asset->size;
  guint64 got                      = 0;
  guint8  buf[65536];

  if (g_mkdir_with_parents (dir, 0755) != 0)
    {
      int err = errno;

      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (err), "%s: %s", dir, g_strerror (err));
      return NULL;
    }
  message = soup_message_new (SOUP_METHOD_GET, asset->url);
  if (message == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, _ ("Not an address: %s"), asset->url);
      return NULL;
    }
  stream = soup_session_send (session, message, cancellable, error);
  if (stream == NULL)
    return NULL;
  if (!SOUP_STATUS_IS_SUCCESSFUL (soup_message_get_status (message)))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("%s answered %u"), asset->url,
                   soup_message_get_status (message));
      return NULL;
    }
  if (total == 0)
    total = soup_message_headers_get_content_length (soup_message_get_response_headers (message));
  out = g_file_replace (part_file, NULL, FALSE, G_FILE_CREATE_NONE, cancellable, error);
  if (out == NULL)
    return NULL;
  tell (pr, 0.0, _ ("Downloading"));
  for (;;)
    {
      gssize n = g_input_stream_read (stream, buf, sizeof buf, cancellable, error);

      if (n < 0 || (n > 0 && !g_output_stream_write_all (G_OUTPUT_STREAM (out), buf, n, NULL, cancellable, error)))
        {
          g_output_stream_close (G_OUTPUT_STREAM (out), NULL, NULL);
          g_unlink (part);
          return NULL;
        }
      if (n == 0)
        break;
      g_checksum_update (sum, buf, n);
      got += n;
      if (total > 0)
        tell (pr, (double) got / total, NULL);
    }
  if (!g_output_stream_close (G_OUTPUT_STREAM (out), cancellable, error))
    {
      g_unlink (part);
      return NULL;
    }
  if (asset->sha256 != NULL && g_strcmp0 (g_checksum_get_string (sum), asset->sha256) != 0)
    {
      g_unlink (part);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                   _ ("The download of %s does not match what its release says it is"), asset->name);
      return NULL;
    }
  if (g_rename (part, path) != 0)
    {
      int err = errno;

      g_unlink (part);
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (err), "%s: %s", path, g_strerror (err));
      return NULL;
    }
  return g_steal_pointer (&path);
}

/* ------------------------------------------------------------------ */
/* running things */

/* @argv run, waited for (at most @seconds); its output in *@out */
static gboolean
run (const char *const *argv,
     const char        *cwd,
     int                seconds,
     char             **out,
     GCancellable      *cancellable,
     GError           **error)
{
  g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                                         G_SUBPROCESS_FLAGS_STDERR_MERGE |
                                                                         G_SUBPROCESS_FLAGS_STDIN_INHERIT);
  g_autoptr (GSubprocess) proc = NULL;
  g_autofree char *text        = NULL;
  gint64 deadline              = g_get_monotonic_time () + (gint64) seconds * G_USEC_PER_SEC;

  if (cwd != NULL)
    g_subprocess_launcher_set_cwd (launcher, cwd);
  proc = g_subprocess_launcher_spawnv (launcher, argv, error);
  if (proc == NULL)
    return FALSE;
  /* (read as it comes, so a full pipe never stops it) */
  {
    GInputStream     *pipe = g_subprocess_get_stdout_pipe (proc);
    g_autoptr (GString) all = g_string_new (NULL);
    char              buf[4096];

    for (;;)
      {
        gssize n = 0;

        if (g_get_monotonic_time () > deadline)
          {
            g_subprocess_force_exit (proc);
            g_set_error (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, _ ("%s took too long"), argv[0]);
            return FALSE;
          }
        n = g_input_stream_read (pipe, buf, sizeof buf, cancellable, NULL);
        if (n <= 0)
          break;
        g_string_append_len (all, buf, n);
      }
    text = g_string_free (g_steal_pointer (&all), FALSE);
  }
  if (!g_subprocess_wait (proc, cancellable, error))
    return FALSE;
  if (out != NULL)
    *out = g_steal_pointer (&text);
  if (!g_subprocess_get_successful (proc))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("%s failed: %s"), argv[0],
                   out != NULL && *out != NULL ? g_strstrip (*out) : (text != NULL ? g_strstrip (text) : ""));
      return FALSE;
    }
  return TRUE;
}

static char *
apps_dir (void)
{
  const char *teku = g_getenv ("TEKU_APPS_DIR");

  return teku != NULL && *teku != '\0' ? g_strdup (teku) : g_build_filename (g_get_home_dir (), "Applications", NULL);
}

static char *
menu_dir (void)
{
  return g_build_filename (g_get_user_data_dir (), "applications", NULL);
}

static void
refresh_menu (void)
{
  g_autofree char *dir = menu_dir ();
  const char *argv[]   = { "update-desktop-database", dir, NULL };

  if (g_find_program_in_path ("update-desktop-database") != NULL)
    run (argv, NULL, 30, NULL, NULL, NULL);
}

/* A value for a menu entry's Exec: quoted as the specification says */
static char *
exec_quote (const char *path)
{
  g_autoptr (GString) s = g_string_new ("\"");

  for (const char *c = path; *c != '\0'; c++)
    {
      if (strchr ("\"`$\\", *c) != NULL)
        g_string_append_c (s, '\\');
      if (*c == '%')
        g_string_append_c (s, '%');
      g_string_append_c (s, *c);
    }
  g_string_append_c (s, '"');
  return g_string_free (g_steal_pointer (&s), FALSE);
}

static char *
one_line (const char *s)
{
  g_autoptr (GString) out = g_string_new (NULL);

  for (const char *c = s; c != NULL && *c != '\0'; c++)
    if (!g_ascii_iscntrl (*c))
      g_string_append_c (out, *c);
  return g_strstrip (g_string_free (g_steal_pointer (&out), FALSE));
}

static gboolean
write_menu (const char *file,
            const char *name,
            const char *exec,
            const char *icon,
            const char *mark,
            GError    **error)
{
  g_autofree char *dir     = menu_dir ();
  g_autofree char *path    = g_build_filename (dir, file, NULL);
  g_autofree char *quoted  = exec_quote (exec);
  g_autofree char *shown   = one_line (name);
  g_autofree char *text    = NULL;

  g_mkdir_with_parents (dir, 0755);
  text = g_strdup_printf ("[Desktop Entry]\nType=Application\nName=%s\nExec=%s %%U\nIcon=%s\nTerminal=false\n"
                          "Categories=Utility;\n%s\n",
                          shown, quoted, icon != NULL ? icon : "application-x-executable", mark);
  if (!g_file_set_contents (path, text, -1, error))
    return FALSE;
  refresh_menu ();
  return TRUE;
}

/* The menu-safe ID of a file name (Flamingo Files' and Teku's): "Foo
 * App-1.2-x86_64.AppImage" → "foo-app-1.2-x86_64" */
static char *
menu_id (const char *file)
{
  g_autofree char *stem = g_strdup (file);
  char            *dot  = strrchr (stem, '.');

  if (dot != NULL)
    *dot = '\0';
  for (char *c = stem; *c != '\0'; c++)
    {
      *c = g_ascii_tolower (*c);
      if (!g_ascii_islower (*c) && !g_ascii_isdigit (*c) && *c != '.' && *c != '_' && *c != '-')
        *c = '-';
    }
  return g_steal_pointer (&stem);
}

/* ------------------------------------------------------------------ */
/* the kinds' installing */

/* An extracted file that may be a link to another (AppImages chain them:
 * .DirIcon to NAME.png to usr/share/icons/…), each target extracted in
 * turn; the real file, only ever inside @root, or NULL */
static char *
appimage_follow (const char *path,
                 const char *tmp,
                 const char *root,
                 const char *rel)
{
  g_autofree char *at = g_strdup (rel);

  for (int i = 0; i < 8; i++)
    {
      g_autofree char *full   = g_canonicalize_filename (at, root);
      g_autofree char *target = NULL;
      g_autofree char *dir    = NULL;
      g_autofree char *next   = NULL;

      if (!g_str_has_prefix (full, root))
        return NULL;
      if (!g_file_test (full, G_FILE_TEST_IS_SYMLINK))
        return g_file_test (full, G_FILE_TEST_IS_REGULAR) ? g_steal_pointer (&full) : NULL;
      target = g_file_read_link (full, NULL);
      if (target == NULL || g_path_is_absolute (target))
        return NULL;
      dir  = g_path_get_dirname (at);
      next = g_build_filename (dir, target, NULL);
      {
        g_autofree char *canon   = g_canonicalize_filename (next, root);
        const char      *inside  = canon + strlen (root);
        const char      *again[] = { path, "--appimage-extract", NULL, NULL };

        if (!g_str_has_prefix (canon, root) || *inside != '/')
          return NULL;
        again[2] = inside + 1;
        run (again, tmp, 30, NULL, NULL, NULL);
        g_set_str (&at, inside + 1);
      }
    }
  return NULL;
}

/* An AppImage's name and icon, as Flamingo Files reads them: its own
 * menu entry's Name and its .DirIcon, extracted (the icon kept beside
 * Files' others) */
static void
appimage_metadata (const char *path,
                   const char *id,
                   char      **name,
                   char      **icon)
{
  g_autofree char *tmp  = g_dir_make_tmp ("flamingo-store-appimage-XXXXXX", NULL);
  g_autofree char *root = NULL;
  const char *desk[]    = { path, "--appimage-extract", "*.desktop", NULL };
  const char *diricon[] = { path, "--appimage-extract", ".DirIcon", NULL };

  if (tmp == NULL)
    return;
  root = g_build_filename (tmp, "squashfs-root", NULL);
  if (run (desk, tmp, 30, NULL, NULL, NULL))
    {
      g_autoptr (GDir) dir = g_dir_open (root, 0, NULL);
      const char      *f   = NULL;

      while (dir != NULL && (f = g_dir_read_name (dir)) != NULL)
        if (g_str_has_suffix (f, ".desktop"))
          {
            g_autofree char *dp = appimage_follow (path, tmp, root, f);
            g_autoptr (GKeyFile) keys = g_key_file_new ();

            if (dp != NULL && g_key_file_load_from_file (keys, dp, G_KEY_FILE_NONE, NULL))
              *name = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_NAME, NULL);
            break;
          }
      if (run (diricon, tmp, 30, NULL, NULL, NULL))
        {
          g_autofree char *real = appimage_follow (path, tmp, root, ".DirIcon");

          if (real != NULL)
            {
              g_autofree char *bytes = NULL;
              gsize            len   = 0;

              if (g_file_get_contents (real, &bytes, &len, NULL) && len > 0)
                {
                  gboolean         png   = len > 4 && memcmp (bytes, "\x89PNG", 4) == 0;
                  g_autofree char *icons = g_build_filename (g_get_user_data_dir (), "icons", "teku", NULL);
                  g_autofree char *dest  = NULL;

                  dest = g_strdup_printf ("%s/%s.%s", icons, id, png ? "png" : "svg");
                  if (g_mkdir_with_parents (icons, 0755) == 0 && g_file_set_contents (dest, bytes, len, NULL))
                    *icon = g_steal_pointer (&dest);
                }
            }
        }
    }
  {
    const char *rm[] = { "rm", "-rf", "--", tmp, NULL };

    run (rm, NULL, 60, NULL, NULL, NULL);
  }
}

static gboolean
remove_menu (const char *menu)
{
  if (menu == NULL)
    return TRUE;
  g_unlink (menu);
  refresh_menu ();
  return TRUE;
}

static gboolean
install_appimage (const char        *file,
                  const char        *asset_name,
                  BzGithubApp       *app,
                  const BzGithubApp *was,
                  GError           **error)
{
  g_autofree char *dir   = apps_dir ();
  g_autofree char *dest  = g_build_filename (dir, asset_name, NULL);
  g_autofree char *id    = menu_id (asset_name);
  g_autofree char *name  = NULL;
  g_autofree char *icon  = NULL;
  g_autofree char *menu  = NULL;
  g_autofree char *mark  = NULL;
  g_autoptr (GFile) from = g_file_new_for_path (file);
  g_autoptr (GFile) to   = g_file_new_for_path (dest);

  g_mkdir_with_parents (dir, 0755);
  /* (another's file of that name is never replaced; its own old one is) */
  if (g_file_test (dest, G_FILE_TEST_EXISTS) && (was == NULL || g_strcmp0 (was->installed, dest) != 0))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS, _ ("%s is in your Applications folder already"), asset_name);
      return FALSE;
    }
  if (!g_file_move (from, to, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, error))
    return FALSE;
  g_chmod (dest, 0755);
  appimage_metadata (dest, id, &name, &icon);

  /* (the old build's menu entry and icon go: the new one's take their place) */
  if (was != NULL && g_strcmp0 (was->installed, dest) != 0 && was->installed != NULL)
    g_unlink (was->installed);
  if (was != NULL && was->menu != NULL)
    g_unlink (was->menu);
  if (was != NULL && was->icon != NULL && g_strcmp0 (was->icon, icon) != 0 && strstr (was->icon, "/icons/teku/") != NULL)
    g_unlink (was->icon);

  mark = g_strdup_printf ("X-Teku-AppImage=%s\nX-Flamingo-GitHub=%s/%s", dest, app->owner, app->repo);
  menu = g_strdup_printf ("teku-%s.desktop", id);
  if (!write_menu (menu, name != NULL && *name != '\0' ? name : app->title, dest, icon, mark, error))
    return FALSE;
  g_set_str (&app->installed, dest);
  g_free (app->menu);
  app->menu = g_build_filename (g_get_user_data_dir (), "applications", menu, NULL);
  if (icon != NULL)
    g_set_str (&app->icon, icon);
  if (name != NULL && *name != '\0')
    g_set_str (&app->title, name);
  return TRUE;
}

static gboolean
install_flatpak (const char  *file,
                 BzGithubApp *app,
                 gboolean     again,
                 GError     **error)
{
  g_autoptr (GFile) bundle_file         = g_file_new_for_path (file);
  g_autoptr (FlatpakBundleRef) bundle   = NULL;
  const char *argv[]                    = { "flatpak", "install", "--user", "--noninteractive", "--assumeyes",
                                            again ? "--reinstall" : "--or-update", "--bundle", file, NULL };
  g_autofree char *out                  = NULL;

  bundle = flatpak_bundle_ref_new (bundle_file, error);
  if (bundle == NULL)
    return FALSE;
  if (!run (argv, NULL, 60 * 30, &out, NULL, error))
    return FALSE;
  g_set_str (&app->installed, flatpak_ref_get_name (FLATPAK_REF (bundle)));
  return TRUE;
}

/* The package in a file, and the command that installs it */
static gboolean
native_name (const char *file,
             const char *native,
             char      **name,
             GError    **error)
{
  g_autofree char *out = NULL;

  if (g_strcmp0 (native, "pacman") == 0)
    {
      const char *argv[] = { "pacman", "-Qqp", file, NULL };

      if (!run (argv, NULL, 60, &out, NULL, error))
        return FALSE;
      /* (its name, then its version) */
      out = g_strstrip (out);
      if (strchr (out, ' ') != NULL)
        *strchr (out, ' ') = '\0';
    }
  else if (g_strcmp0 (native, "apt") == 0)
    {
      const char *argv[] = { "dpkg-deb", "--field", file, "Package", NULL };

      if (!run (argv, NULL, 60, &out, NULL, error))
        return FALSE;
    }
  else
    {
      const char *argv[] = { "rpm", "-qp", "--queryformat", "%{NAME}", file, NULL };

      if (!run (argv, NULL, 60, &out, NULL, error))
        return FALSE;
    }
  out = g_strstrip (out);
  if (*out == '\0')
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, _ ("Could not read the package’s name"));
      return FALSE;
    }
  *name = g_steal_pointer (&out);
  return TRUE;
}

static gboolean
install_native (const char  *file,
                BzGithubApp *app,
                const char  *native,
                GError     **error)
{
  g_autofree char *name = NULL;
  g_autofree char *out  = NULL;
  const char *pacman[]  = { "pkexec", "pacman", "-U", "--noconfirm", file, NULL };
  const char *apt[]     = { "pkexec", "env", "DEBIAN_FRONTEND=noninteractive", "apt-get", "install", "--yes", file, NULL };
  const char *dnf[]     = { "pkexec", "dnf", "--assumeyes", "install", file, NULL };
  const char *zypper[]  = { "pkexec", "zypper", "--non-interactive", "install", "--allow-unsigned-rpm", file, NULL };
  const char *const *argv = g_strcmp0 (native, "pacman") == 0 ? pacman
                            : g_strcmp0 (native, "apt") == 0  ? apt
                            : g_strcmp0 (native, "dnf") == 0  ? dnf
                                                              : zypper;

  if (native == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, _ ("This system’s packages can’t be installed here"));
      return FALSE;
    }
  if (!native_name (file, native, &name, error))
    return FALSE;
  if (!run (argv, NULL, 60 * 30, &out, NULL, error))
    return FALSE;
  g_set_str (&app->installed, name);
  return TRUE;
}

/* The program in an unpacked folder: an executable file (an ELF one), named
 * as the repository is when one is, else the biggest; and an icon named so */
static void
find_program (const char *root,
              const char *repo,
              int         depth,
              char      **program,
              guint64    *program_size,
              gboolean   *program_named,
              char      **icon,
              int        *icon_rank)
{
  g_autoptr (GDir) dir     = g_dir_open (root, 0, NULL);
  g_autofree char *lrepo   = g_ascii_strdown (repo, -1);
  const char      *name    = NULL;

  while (dir != NULL && (name = g_dir_read_name (dir)) != NULL)
    {
      g_autofree char *path  = g_build_filename (root, name, NULL);
      g_autofree char *lname = g_ascii_strdown (name, -1);
      GStatBuf         st;

      if (g_lstat (path, &st) != 0 || S_ISLNK (st.st_mode))
        continue;
      if (S_ISDIR (st.st_mode))
        {
          if (depth < 3)
            find_program (path, repo, depth + 1, program, program_size, program_named, icon, icon_rank);
          continue;
        }
      if (!S_ISREG (st.st_mode))
        continue;
      if ((g_str_has_suffix (lname, ".png") || g_str_has_suffix (lname, ".svg")) && strstr (lname, lrepo) != NULL)
        {
          /* (an SVG, or the biggest PNG) */
          int rank = g_str_has_suffix (lname, ".svg") ? 1 << 30 : (int) MIN (st.st_size, G_MAXINT / 2);

          if (rank > *icon_rank)
            *icon_rank = rank, g_set_str (icon, path);
          continue;
        }
      {
        char  magic[4] = { 0 };
        FILE *f        = g_fopen (path, "rb");
        gboolean elf   = FALSE;

        if (f != NULL)
          {
            elf = fread (magic, 1, 4, f) == 4 && memcmp (magic, "\177ELF", 4) == 0;
            fclose (f);
          }
        if (!elf || g_str_has_suffix (lname, ".so") || strstr (lname, ".so.") != NULL)
          continue;
        {
          gboolean named = g_strcmp0 (lname, lrepo) == 0 || g_str_has_prefix (lname, lrepo);

          if ((named && !*program_named) || (named == *program_named && (guint64) st.st_size > *program_size))
            {
              g_set_str (program, path);
              *program_size  = st.st_size;
              *program_named = named;
            }
        }
      }
    }
}

static gboolean
install_archive (const char        *file,
                 const char        *asset_name,
                 BzGithubApp       *app,
                 const BzGithubApp *was,
                 GError           **error)
{
  g_autofree char *dir      = apps_dir ();
  g_autofree char *folder   = was != NULL && was->installed != NULL ? g_strdup (was->installed)
                                                                    : g_build_filename (dir, app->repo, NULL);
  g_autofree char *staging  = g_strdup_printf ("%s/.%s.part", dir, app->repo);
  g_autofree char *old      = g_strdup_printf ("%s/.%s.old", dir, app->repo);
  g_autofree char *lower    = g_ascii_strdown (asset_name, -1);
  g_autofree char *program  = NULL;
  g_autofree char *icon     = NULL;
  g_autofree char *mark     = NULL;
  g_autofree char *menu     = NULL;
  guint64          size     = 0;
  gboolean         named    = FALSE;
  int              rank     = -1;
  const char      *rm_staging[] = { "rm", "-rf", "--", staging, NULL };
  const char      *rm_old[]     = { "rm", "-rf", "--", old, NULL };

  if (was == NULL && g_file_test (folder, G_FILE_TEST_EXISTS))
    {
      g_free (folder);
      folder = g_strdup_printf ("%s/%s-%s", dir, app->repo, app->owner);
      if (g_file_test (folder, G_FILE_TEST_EXISTS))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS, _ ("%s is in your Applications folder already"), app->repo);
          return FALSE;
        }
    }
  run (rm_staging, NULL, 120, NULL, NULL, NULL);
  if (g_mkdir_with_parents (staging, 0755) != 0)
    {
      int err = errno;

      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (err), "%s: %s", staging, g_strerror (err));
      return FALSE;
    }
  /* (bsdtar reads every kind; else tar's and unzip's own) */
  {
    gboolean ok = FALSE;

    if (g_find_program_in_path ("bsdtar") != NULL)
      {
        const char *argv[] = { "bsdtar", "-xf", file, "-C", staging, NULL };

        ok = run (argv, NULL, 60 * 10, NULL, NULL, error);
      }
    else if (g_str_has_suffix (lower, ".zip"))
      {
        const char *argv[] = { "unzip", "-q", "-o", file, "-d", staging, NULL };

        ok = run (argv, NULL, 60 * 10, NULL, NULL, error);
      }
    else
      {
        const char *argv[] = { "tar", "-xf", file, "-C", staging, NULL };

        ok = run (argv, NULL, 60 * 10, NULL, NULL, error);
      }
    if (!ok)
      {
        run (rm_staging, NULL, 120, NULL, NULL, NULL);
        return FALSE;
      }
  }
  /* (one folder at the top: its insides are the app's folder) */
  {
    g_autoptr (GDir) d     = g_dir_open (staging, 0, NULL);
    const char      *first = d != NULL ? g_dir_read_name (d) : NULL;
    const char      *more  = first != NULL ? g_dir_read_name (d) : NULL;
    g_autofree char *inner = first != NULL ? g_build_filename (staging, first, NULL) : NULL;

    if (first != NULL && more == NULL && g_file_test (inner, G_FILE_TEST_IS_DIR))
      {
        g_autofree char *lifted = g_strconcat (staging, ".lift", NULL);

        g_clear_pointer (&d, g_dir_close);
        if (g_rename (inner, lifted) == 0)
          {
            run (rm_staging, NULL, 120, NULL, NULL, NULL);
            g_rename (lifted, staging);
          }
      }
  }
  find_program (staging, app->repo, 0, &program, &size, &named, &icon, &rank);
  if (program == NULL)
    {
      run (rm_staging, NULL, 120, NULL, NULL, NULL);
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _ ("There is no program in %s"), asset_name);
      return FALSE;
    }
  g_chmod (program, 0755);
  /* (the old folder kept until the new one is in place) */
  run (rm_old, NULL, 120, NULL, NULL, NULL);
  if (g_file_test (folder, G_FILE_TEST_EXISTS) && g_rename (folder, old) != 0)
    {
      int err = errno;

      run (rm_staging, NULL, 120, NULL, NULL, NULL);
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (err), "%s: %s", folder, g_strerror (err));
      return FALSE;
    }
  if (g_rename (staging, folder) != 0)
    {
      int err = errno;

      g_rename (old, folder);
      run (rm_staging, NULL, 120, NULL, NULL, NULL);
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (err), "%s: %s", folder, g_strerror (err));
      return FALSE;
    }
  run (rm_old, NULL, 120, NULL, NULL, NULL);
  /* (what was found, now where it is) */
  {
    g_autofree char *p = g_strconcat (folder, program + strlen (staging), NULL);
    g_autofree char *i = icon != NULL ? g_strconcat (folder, icon + strlen (staging), NULL) : NULL;

    g_set_str (&program, p);
    g_set_str (&icon, i);
  }
  mark = g_strdup_printf ("X-Flamingo-GitHub=%s/%s", app->owner, app->repo);
  {
    g_autofree char *who = g_ascii_strdown (app->owner, -1);
    g_autofree char *what = g_ascii_strdown (app->repo, -1);

    menu = g_strdup_printf ("flamingo-github-%s-%s.desktop", who, what);
  }
  if (!write_menu (menu, app->title, program, icon, mark, error))
    return FALSE;
  g_set_str (&app->installed, folder);
  g_free (app->menu);
  app->menu = g_build_filename (g_get_user_data_dir (), "applications", menu, NULL);
  if (icon != NULL)
    g_set_str (&app->icon, icon);
  return TRUE;
}

/* Whether the owner is the project (its organization's picture is then its
 * logo): their names alike, letters and digits alone and case aside, one the
 * start of the other (zed-industries/zed), or most of them the same; a
 * person's picture is not an app's icon (ssserch/Kaint) */
static gboolean
owner_is_project (const char *owner,
                  const char *repo)
{
  g_autoptr (GString) a = g_string_new (NULL);
  g_autoptr (GString) b = g_string_new (NULL);

  for (const char *s = owner; s != NULL && *s != '\0'; s++)
    if (g_ascii_isalnum (*s))
      g_string_append_c (a, g_ascii_tolower (*s));
  for (const char *s = repo; s != NULL && *s != '\0'; s++)
    if (g_ascii_isalnum (*s))
      g_string_append_c (b, g_ascii_tolower (*s));
  if (a->len < 3 || b->len < 3)
    return a->len > 0 && g_strcmp0 (a->str, b->str) == 0;
  if (g_str_has_prefix (a->str, b->str) || g_str_has_prefix (b->str, a->str))
    return TRUE;
  /* (or most of the shorter one, five letters at least: obsidianmd/obsidian-releases) */
  {
    gsize same = 0;

    while (same < a->len && same < b->len && a->str[same] == b->str[same])
      same++;
    return same >= 5 && same * 4 >= MIN (a->len, b->len) * 3;
  }
}

/* The owner's picture, as the app's icon when it brings none of its own and
 * the owner is the project (owner_is_project) */
static char *
fetch_avatar (SoupSession     *session,
              const char      *url,
              const char      *owner,
              GCancellable    *cancellable)
{
  g_autofree char *dir             = g_build_filename (g_get_user_data_dir (), "flamingo-store", "github", NULL);
  g_autofree char *lower           = g_ascii_strdown (owner, -1);
  g_autofree char *path            = g_strdup_printf ("%s/%s.png", dir, lower);
  g_autofree char *sized           = NULL;
  g_autoptr (SoupMessage) message  = NULL;
  g_autoptr (GBytes) body          = NULL;

  if (url == NULL)
    return NULL;
  if (g_file_test (path, G_FILE_TEST_IS_REGULAR))
    return g_steal_pointer (&path);
  sized   = g_strdup_printf ("%s%ss=256", url, strchr (url, '?') != NULL ? "&" : "?");
  message = soup_message_new (SOUP_METHOD_GET, sized);
  if (message == NULL)
    return NULL;
  body = soup_session_send_and_read (session, message, cancellable, NULL);
  if (body == NULL || !SOUP_STATUS_IS_SUCCESSFUL (soup_message_get_status (message)) || g_bytes_get_size (body) < 8)
    return NULL;
  g_mkdir_with_parents (dir, 0755);
  if (!g_file_set_contents (path, g_bytes_get_data (body, NULL), g_bytes_get_size (body), NULL))
    return NULL;
  return g_steal_pointer (&path);
}

/* "Kaint" for ssserch/Kaint, "Some App" for some-app */
static char *
title_of (const char *repo)
{
  g_auto (GStrv) words    = g_regex_split_simple ("[-_ .]+", repo, 0, 0);
  g_autoptr (GString) out = g_string_new (NULL);

  for (guint i = 0; words[i] != NULL; i++)
    {
      if (*words[i] == '\0')
        continue;
      if (out->len > 0)
        g_string_append_c (out, ' ');
      g_string_append_c (out, g_ascii_toupper (words[i][0]));
      g_string_append (out, words[i] + 1);
    }
  return g_string_free (g_steal_pointer (&out), FALSE);
}

/* Installs @asset of @release (an update when @was is the tracked app it
 * replaces): the tracked app, as it is now */
BzGithubApp *
bz_github_install (SoupSession           *session,
                   const BzGithubRelease *release,
                   const BzGithubAsset   *asset,
                   const BzGithubApp     *was,
                   gboolean               prerelease,
                   const char            *native,
                   BzGithubProgress       progress,
                   gpointer               user_data,
                   GCancellable          *cancellable,
                   GError               **error)
{
  g_autoptr (BzGithubApp) app = was != NULL ? bz_github_app_copy (was) : g_new0 (BzGithubApp, 1);
  g_autofree char *file       = NULL;
  Progress         pr         = { progress, user_data, 0.0, 0.8, -1 };
  gboolean         ok         = FALSE;

  if (was != NULL && was->kind != asset->kind)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, _ ("The new release’s file is of another kind"));
      return NULL;
    }
  g_set_str (&app->owner, release->owner);
  g_set_str (&app->repo, release->repo);
  app->kind       = asset->kind;
  app->prerelease = prerelease;
  g_set_str (&app->tag, release->tag);
  g_free (app->pattern);
  app->pattern = bz_github_pattern (asset->name, release->tag);
  if (release->description != NULL)
    g_set_str (&app->description, release->description);
  g_set_str (&app->html_url, release->html_url);
  if (app->title == NULL)
    app->title = title_of (release->repo);

  file = download (session, asset, &pr, cancellable, error);
  if (file == NULL)
    return NULL;
  if (progress != NULL)
    progress (0.85, _ ("Installing"), user_data);

  switch (asset->kind)
    {
    case BZ_GITHUB_KIND_APPIMAGE:
      ok = install_appimage (file, asset->name, app, was, error);
      break;
    case BZ_GITHUB_KIND_FLATPAK:
      ok = install_flatpak (file, app, was != NULL, error);
      break;
    case BZ_GITHUB_KIND_NATIVE:
      ok = install_native (file, app, native, error);
      break;
    case BZ_GITHUB_KIND_ARCHIVE:
      ok = install_archive (file, asset->name, app, was, error);
      break;
    case BZ_GITHUB_KIND_NONE:
    default:
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, _ ("This file can’t be installed"));
      break;
    }
  /* (the download goes: it is in place, or it failed) */
  g_unlink (file);
  if (!ok)
    return NULL;
  if (app->icon == NULL && owner_is_project (release->owner, release->repo))
    app->icon = fetch_avatar (session, release->avatar_url, release->owner, cancellable);
  if (!bz_github_apps_put (app, error))
    return NULL;
  if (progress != NULL)
    progress (1.0, NULL, user_data);
  return g_steal_pointer (&app);
}

/* Removes what the tracked app installed, and stops following it */
gboolean
bz_github_remove (const BzGithubApp *app,
                  const char        *native,
                  GCancellable      *cancellable,
                  GError           **error)
{
  g_autofree char *key = bz_github_app_key (app);
  g_autofree char *out = NULL;

  switch (app->kind)
    {
    case BZ_GITHUB_KIND_APPIMAGE:
      if (app->installed != NULL && g_unlink (app->installed) != 0 && errno != ENOENT)
        {
          int err = errno;

          g_set_error (error, G_IO_ERROR, g_io_error_from_errno (err), "%s: %s", app->installed, g_strerror (err));
          return FALSE;
        }
      if (app->icon != NULL && strstr (app->icon, "/icons/teku/") != NULL)
        g_unlink (app->icon);
      remove_menu (app->menu);
      break;
    case BZ_GITHUB_KIND_FLATPAK:
      if (app->installed != NULL)
        {
          const char *argv[] = { "flatpak", "uninstall", "--user", "--noninteractive", "--assumeyes", app->installed, NULL };

          if (!run (argv, NULL, 60 * 10, &out, cancellable, error))
            return FALSE;
        }
      break;
    case BZ_GITHUB_KIND_NATIVE:
      if (app->installed != NULL)
        {
          const char *pacman[] = { "pkexec", "pacman", "-R", "--noconfirm", app->installed, NULL };
          const char *apt[]    = { "pkexec", "env", "DEBIAN_FRONTEND=noninteractive", "apt-get", "remove", "--yes", app->installed, NULL };
          const char *dnf[]    = { "pkexec", "dnf", "--assumeyes", "remove", app->installed, NULL };
          const char *zypper[] = { "pkexec", "zypper", "--non-interactive", "remove", app->installed, NULL };
          const char *const *argv = g_strcmp0 (native, "pacman") == 0 ? pacman
                                    : g_strcmp0 (native, "apt") == 0  ? apt
                                    : g_strcmp0 (native, "dnf") == 0  ? dnf
                                                                      : zypper;

          if (!run (argv, NULL, 60 * 10, &out, cancellable, error))
            return FALSE;
        }
      break;
    case BZ_GITHUB_KIND_ARCHIVE:
      if (app->installed != NULL)
        {
          g_autofree char *dir = apps_dir ();
          const char *argv[]   = { "rm", "-rf", "--", app->installed, NULL };

          /* (only a folder of ~/Applications) */
          if (!g_str_has_prefix (app->installed, dir) || strstr (app->installed, "/../") != NULL ||
              g_strcmp0 (app->installed, dir) == 0)
            {
              g_set_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, _ ("%s is not in your Applications folder"),
                           app->installed);
              return FALSE;
            }
          if (!run (argv, NULL, 120, NULL, cancellable, error))
            return FALSE;
        }
      remove_menu (app->menu);
      break;
    case BZ_GITHUB_KIND_NONE:
    default:
      break;
    }
  if (!bz_github_apps_drop (key, error))
    return FALSE;
  /* (the owner's picture goes with their last app followed) */
  if (app->icon != NULL && strstr (app->icon, "/flamingo-store/github/") != NULL)
    {
      g_autoptr (GPtrArray) apps = bz_github_apps_load ();
      gboolean used              = FALSE;

      for (guint i = 0; i < apps->len && !used; i++)
        used = g_strcmp0 (((BzGithubApp *) g_ptr_array_index (apps, i))->icon, app->icon) == 0;
      if (!used)
        g_unlink (app->icon);
    }
  return TRUE;
}
