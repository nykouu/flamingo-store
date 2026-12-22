/* bz-upstream-metainfo.c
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

/* The metadata a project keeps itself, for the packages no catalogue has.
 *
 * Arch's AppStream catalogue covers its repositories only: a package from
 * the AUR has a name, a line of description and a link, even when its
 * project writes a full metainfo file. When such a package's page opens
 * and its link is a GitHub repository, this looks for that file in the
 * repository (one request for the list of its files, one for the file) and
 * fills the entry from it with the parser the catalogues use.
 *
 * What it found is kept in the cache for a week, and so is finding nothing,
 * so a repository is asked once: GitHub allows 60 requests an hour to whoever
 * is not signed in. */

#define G_LOG_DOMAIN  "FLAMINGO-STORE::UPSTREAM"
#define BAZAAR_MODULE "entry"

#include "config.h"

#include <appstream.h>
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#include "bz-appstream-parser.h"
#include "bz-async-texture.h"
#include "bz-entry-cache-manager.h"
#include "bz-entry-group.h"
#include "bz-upstream-metainfo.h"
#include "io.h"

#define TREE_URL  "https://api.github.com/repos/%s/%s/git/trees/HEAD?recursive=1"
#define RAW_URL   "https://raw.githubusercontent.com/%s/%s/HEAD/%s"
#define KEEP_FOR  (7 * 24 * 60 * 60)
#define DATA_KEY  "flamingo-store-upstream"

/* owner and repository of a GitHub link: https://github.com/OWNER/REPO… */
static gboolean
parse_github (const char *url,
              char      **out_owner,
              char      **out_repo)
{
  g_autoptr (GUri) uri  = NULL;
  g_auto (GStrv) parts  = NULL;
  const char *host      = NULL;
  const char *path      = NULL;
  char       *repo      = NULL;

  if (url == NULL)
    return FALSE;
  uri = g_uri_parse (url, G_URI_FLAGS_NONE, NULL);
  if (uri == NULL)
    return FALSE;
  host = g_uri_get_host (uri);
  if (host == NULL || (g_ascii_strcasecmp (host, "github.com") != 0 &&
                       g_ascii_strcasecmp (host, "www.github.com") != 0))
    return FALSE;

  path  = g_uri_get_path (uri);
  parts = g_strsplit (path != NULL && *path == '/' ? path + 1 : path != NULL ? path : "", "/", 3);
  if (parts[0] == NULL || parts[1] == NULL || *parts[0] == '\0' || *parts[1] == '\0')
    return FALSE;

  repo = g_strdup (parts[1]);
  if (g_str_has_suffix (repo, ".git"))
    repo[strlen (repo) - 4] = '\0';
  /* (names GitHub allows: letters, digits and -_.) */
  for (const char *p = parts[0]; *p != '\0'; p++)
    if (!g_ascii_isalnum (*p) && *p != '-' && *p != '_' && *p != '.')
      {
        g_free (repo);
        return FALSE;
      }
  for (const char *p = repo; *p != '\0'; p++)
    if (!g_ascii_isalnum (*p) && *p != '-' && *p != '_' && *p != '.')
      {
        g_free (repo);
        return FALSE;
      }

  *out_owner = g_strdup (parts[0]);
  *out_repo  = repo;
  return TRUE;
}

/* Removes @file and what it holds (only the store's own temporary folders) */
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

/* a test's, an example's or a dependency's file */
static gboolean
is_elsewhere (const char *down)
{
  return strstr (down, "test") != NULL || strstr (down, "example") != NULL ||
         strstr (down, "node_modules/") != NULL || strstr (down, "vendor/") != NULL ||
         strstr (down, "third_party/") != NULL || strstr (down, "subprojects/") != NULL;
}

static GBytes *
http_get (SoupSession  *session,
          const char   *url,
          GCancellable *cancellable,
          GError      **error)
{
  g_autoptr (SoupMessage) message = soup_message_new (SOUP_METHOD_GET, url);
  g_autoptr (GBytes) bytes        = NULL;

  if (message == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Not an address: %s", url);
      return NULL;
    }
  soup_message_headers_append (soup_message_get_request_headers (message),
                               "Accept", "application/vnd.github+json");
  bytes = soup_session_send_and_read (session, message, cancellable, error);
  if (bytes == NULL)
    return NULL;
  if (soup_message_get_status (message) != SOUP_STATUS_OK)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s answered %u", url,
                   soup_message_get_status (message));
      return NULL;
    }
  return g_steal_pointer (&bytes);
}

/* How likely @path is the app's own metainfo: below 0, not at all */
static int
score_path (const char *path,
            const char *repo,
            const char *name)
{
  g_autofree char *down = g_ascii_strdown (path, -1);
  g_autofree char *base = g_path_get_basename (down);
  g_autofree char *rdown = g_ascii_strdown (repo, -1);
  int              score = 0;
  gboolean         in    = g_str_has_suffix (down, ".xml.in");

  if (!g_str_has_suffix (down, ".metainfo.xml") && !g_str_has_suffix (down, ".appdata.xml") &&
      !g_str_has_suffix (down, ".metainfo.xml.in") && !g_str_has_suffix (down, ".appdata.xml.in"))
    return -1;
  /* (a test's, an example's or a dependency's) */
  if (is_elsewhere (down))
    return -1;

  if (strstr (base, rdown) != NULL || (name != NULL && strstr (base, name) != NULL))
    score += 4;
  if (in)
    score -= 2;
  return score + 10;
}

/* ------------------------------------------------------------------ */
/* screenshots that load */

#define MAX_SHOTS     6
#define MIN_SHOT_SIZE (12 * 1024)
/* (a picture's header, where its size is written, is in its first bytes) */
#define HEAD_BYTES    (64 * 1024)
#define HEAD_BYTES_LAST 65535

static guint
be16 (const guchar *p)
{
  return ((guint) p[0] << 8) | p[1];
}

static guint
le16 (const guchar *p)
{
  return ((guint) p[1] << 8) | p[0];
}

static guint
be32 (const guchar *p)
{
  return ((guint) p[0] << 24) | ((guint) p[1] << 16) | ((guint) p[2] << 8) | p[3];
}

/* A picture's width and height from its first bytes: PNG, GIF, WebP and
 * JPEG. FALSE when they don't say (another kind, or cut too soon). */
static gboolean
image_size (const guchar *d,
            gsize         n,
            guint        *width,
            guint        *height)
{
  if (n >= 24 && memcmp (d, "\x89PNG\r\n\x1a\n", 8) == 0 && memcmp (d + 12, "IHDR", 4) == 0)
    {
      *width  = be32 (d + 16);
      *height = be32 (d + 20);
      return TRUE;
    }
  if (n >= 10 && (memcmp (d, "GIF87a", 6) == 0 || memcmp (d, "GIF89a", 6) == 0))
    {
      *width  = le16 (d + 6);
      *height = le16 (d + 8);
      return TRUE;
    }
  if (n >= 30 && memcmp (d, "RIFF", 4) == 0 && memcmp (d + 8, "WEBP", 4) == 0)
    {
      if (memcmp (d + 12, "VP8 ", 4) == 0)
        {
          *width  = le16 (d + 26) & 0x3fff;
          *height = le16 (d + 28) & 0x3fff;
          return TRUE;
        }
      if (memcmp (d + 12, "VP8L", 4) == 0)
        {
          guint32 bits = d[21] | ((guint32) d[22] << 8) | ((guint32) d[23] << 16) | ((guint32) d[24] << 24);

          *width  = (bits & 0x3fff) + 1;
          *height = ((bits >> 14) & 0x3fff) + 1;
          return TRUE;
        }
      if (memcmp (d + 12, "VP8X", 4) == 0)
        {
          *width  = (d[24] | (d[25] << 8) | (d[26] << 16)) + 1;
          *height = (d[27] | (d[28] << 8) | (d[29] << 16)) + 1;
          return TRUE;
        }
      return FALSE;
    }
  if (n >= 4 && d[0] == 0xff && d[1] == 0xd8)
    {
      gsize i = 2;

      /* (the markers up to the frame's: SOF0 to SOF15, but DHT, JPG, DAC) */
      while (i + 9 < n)
        {
          guchar marker = 0;
          guint  len    = 0;

          if (d[i] != 0xff)
            return FALSE;
          marker = d[i + 1];
          if (marker == 0xff)
            {
              i++;
              continue;
            }
          if (marker == 0xd8 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7))
            {
              i += 2;
              continue;
            }
          len = be16 (d + i + 2);
          if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc)
            {
              *height = be16 (d + i + 5);
              *width  = be16 (d + i + 7);
              return TRUE;
            }
          if (len < 2)
            return FALSE;
          i += 2 + len;
        }
    }
  return FALSE;
}

/* Whether a picture of this size can be a screenshot: not a banner, a
 * badge, a logo or a strip (a phone's screenshot is tall, but not that
 * tall) */
static gboolean
shot_shape_ok (guint width,
               guint height)
{
  double ratio = 0;

  if (width == 0 || height == 0)
    return FALSE;
  if (width < 400 || height < 240)
    return FALSE;
  ratio = (double) width / (double) height;
  if (ratio > 2.6 || ratio < 1.0 / 2.4)
    return FALSE;
  /* (a square picture that small is a logo; a big square one may be an app) */
  if (ratio > 0.9 && ratio < 1.1 && MAX (width, height) <= 640)
    return FALSE;
  return TRUE;
}

/* Whether @url is a picture big enough to be a screenshot: asks for its
 * first byte only (GitHub's attachments refuse HEAD). The address to use,
 * or NULL. */
static char *
check_image_sized (SoupSession  *session,
                   const char   *url,
                   goffset       min_size,
                   GCancellable *cancellable)
{
  g_autoptr (SoupMessage) message = NULL;
  g_autoptr (GInputStream) body   = NULL;
  g_autofree guchar *head         = NULL;
  gsize               head_len    = 0;
  gboolean            shot        = min_size >= MIN_SHOT_SIZE;
  SoupMessageHeaders *headers     = NULL;
  const char         *type        = NULL;
  const char         *range       = NULL;
  goffset             size        = -1;
  guint               status      = 0;

  message = soup_message_new (SOUP_METHOD_GET, url);
  if (message == NULL)
    return NULL;
  /* (a screenshot: its header too, for its size) */
  soup_message_headers_append (soup_message_get_request_headers (message), "Range",
                               shot ? "bytes=0-" G_STRINGIFY (HEAD_BYTES_LAST) : "bytes=0-0");
  body = soup_session_send (session, message, cancellable, NULL);
  if (body == NULL)
    return NULL;
  if (shot)
    {
      head = g_malloc (HEAD_BYTES);
      if (!g_input_stream_read_all (body, head, HEAD_BYTES, &head_len, cancellable, NULL))
        head_len = 0;
    }
  g_input_stream_close (body, NULL, NULL);

  status  = soup_message_get_status (message);
  headers = soup_message_get_response_headers (message);
  type    = soup_message_headers_get_content_type (headers, NULL);
  if (status != SOUP_STATUS_OK && status != SOUP_STATUS_PARTIAL_CONTENT)
    return NULL;

  /* a file kept in Git LFS: raw.githubusercontent.com gives its pointer */
  if (type != NULL && g_str_has_prefix (type, "text/plain") &&
      g_str_has_prefix (url, "https://raw.githubusercontent.com/"))
    {
      g_autofree char *media = g_strconcat ("https://media.githubusercontent.com/media/",
                                            url + strlen ("https://raw.githubusercontent.com/"), NULL);

      return check_image_sized (session, media, min_size, cancellable);
    }

  /* (a drawing is no screenshot, but it is the best icon) */
  if (type == NULL || !g_str_has_prefix (type, "image/") ||
      (g_str_has_prefix (type, "image/svg") && min_size >= MIN_SHOT_SIZE) ||
      g_str_has_prefix (type, "image/x-icon") || g_str_has_prefix (type, "image/vnd.microsoft.icon"))
    return NULL;

  range = soup_message_headers_get_one (headers, "Content-Range");
  if (range != NULL && strchr (range, '/') != NULL)
    size = g_ascii_strtoll (strchr (range, '/') + 1, NULL, 10);
  else
    size = soup_message_headers_get_content_length (headers);
  /* (an icon, a badge) */
  if (size > 0 && size < min_size)
    return NULL;

  /* (a banner, a logo, a badge drawn big: by its shape; a picture whose
   * header says nothing is kept) */
  if (shot && head_len > 0)
    {
      guint width = 0, height = 0;

      if (image_size (head, head_len, &width, &height) && !shot_shape_ok (width, height))
        {
          g_debug ("not a screenshot (%u × %u): %s", width, height, url);
          return NULL;
        }
    }

  return g_strdup (url);
}

static char *
check_image (SoupSession  *session,
             const char   *url,
             GCancellable *cancellable)
{
  return check_image_sized (session, url, MIN_SHOT_SIZE, cancellable);
}

/* The repository's blob paths, from its tree */
static GPtrArray *
tree_paths (GBytes *tree)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  GPtrArray *paths              = g_ptr_array_new_with_free_func (g_free);

  if (tree == NULL ||
      !json_parser_load_from_data (parser, g_bytes_get_data (tree, NULL), g_bytes_get_size (tree), NULL) ||
      !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    return paths;

  {
    JsonObject *root    = json_node_get_object (json_parser_get_root (parser));
    JsonArray  *entries = json_object_has_member (root, "tree") ? json_object_get_array_member (root, "tree") : NULL;

    for (guint i = 0; entries != NULL && i < json_array_get_length (entries); i++)
      {
        JsonObject *item = json_array_get_object_element (entries, i);
        const char *path = item != NULL ? json_object_get_string_member_with_default (item, "path", NULL) : NULL;

        if (path != NULL && g_strcmp0 (json_object_get_string_member_with_default (item, "type", ""), "blob") == 0)
          g_ptr_array_add (paths, g_strdup (path));
      }
  }
  return paths;
}

static char *
raw_url (const char *owner,
         const char *repo,
         const char *path)
{
  g_autofree char *escaped = g_uri_escape_string (path, "/", FALSE);

  return g_strdup_printf (RAW_URL, owner, repo, escaped);
}

/* A screenshot the metainfo names which no longer loads: the file of the
 * same name elsewhere in the repository, as when its folder moved */
static char *
find_moved (SoupSession  *session,
            const char   *owner,
            const char   *repo,
            const char   *url,
            GPtrArray    *paths,
            GCancellable *cancellable)
{
  g_autofree char *prefix = g_strdup_printf ("https://raw.githubusercontent.com/%s/%s/", owner, repo);
  g_autofree char *base   = NULL;

  if (!g_str_has_prefix (url, prefix) && strstr (url, "github.com/") == NULL)
    return NULL;
  base = g_path_get_basename (url);
  for (guint i = 0; i < paths->len; i++)
    {
      const char      *path = g_ptr_array_index (paths, i);
      g_autofree char *name = g_path_get_basename (path);

      if (g_strcmp0 (name, base) == 0)
        {
          g_autofree char *candidate = raw_url (owner, repo, path);
          char            *found     = check_image (session, candidate, cancellable);

          if (found != NULL)
            return found;
        }
    }
  return NULL;
}

static int
cmp_int64 (gconstpointer a,
           gconstpointer b)
{
  gint64 x = *(const gint64 *) a;
  gint64 y = *(const gint64 *) b;

  return x < y ? -1 : x > y ? 1 : 0;
}

/* The pictures in the README, in order: those that are not badges, logos
 * or buttons */
static GPtrArray *
readme_images (SoupSession  *session,
               const char   *owner,
               const char   *repo,
               GPtrArray    *paths,
               GCancellable *cancellable)
{
  static const char *skip[] = {
    "shields.io", "badge", "badgen", "travis-ci", "codecov", "/workflows/", "logo",
    "icon", "banner", ".svg", "star-history", "contrib.rocks", "sponsor", "ko-fi",
    "buymeacoffee", "liberapay", "paypal", "patreon", "repobeats", "flathub.org/api",
    "get-it-on", "download", "opencollective", "discord", NULL
  };
  g_autoptr (GRegex) markdown = NULL;
  g_autoptr (GRegex) html     = NULL;
  g_autoptr (GBytes) text     = NULL;
  g_autoptr (GPtrArray) found = g_ptr_array_new_with_free_func (g_free);
  g_autofree char *readme     = NULL;
  g_autofree char *dir        = NULL;
  const char *body            = NULL;
  GPtrArray  *shots           = g_ptr_array_new_with_free_func (g_free);

  for (guint i = 0; i < paths->len && readme == NULL; i++)
    {
      const char      *path = g_ptr_array_index (paths, i);
      g_autofree char *down = g_ascii_strdown (path, -1);

      if (g_strcmp0 (down, "readme.md") == 0 || g_strcmp0 (down, "readme.markdown") == 0 ||
          g_strcmp0 (down, "readme") == 0)
        readme = g_strdup (path);
    }
  if (readme == NULL)
    return shots;

  {
    g_autofree char *url = raw_url (owner, repo, readme);

    text = http_get (session, url, cancellable, NULL);
  }
  if (text == NULL)
    return shots;
  body = g_bytes_get_data (text, NULL);
  dir  = g_path_get_dirname (readme);

  markdown = g_regex_new ("!\\[[^\\]]*\\]\\(\\s*<?([^)\\s>]+)", 0, 0, NULL);
  html     = g_regex_new ("<img[^>]+src\\s*=\\s*[\"']([^\"']+)[\"']", G_REGEX_CASELESS, 0, NULL);

  /* in the order they come, whichever kind */
  {
    g_autofree char *copy = g_strndup (body, g_bytes_get_size (text));
    g_autoptr (GMatchInfo) m1 = NULL;
    g_autoptr (GMatchInfo) m2 = NULL;
    GArray *hits = g_array_new (FALSE, FALSE, sizeof (gint64));
    g_autoptr (GPtrArray) urls = g_ptr_array_new_with_free_func (g_free);

    for (int r = 0; r < 2; r++)
      {
        GMatchInfo **mi = r == 0 ? &m1 : &m2;

        g_regex_match (r == 0 ? markdown : html, copy, 0, mi);
        while (g_match_info_matches (*mi))
          {
            int   start = 0;
            gint64 at   = 0;

            g_match_info_fetch_pos (*mi, 1, &start, NULL);
            at = ((gint64) start << 16) | urls->len;
            g_ptr_array_add (urls, g_match_info_fetch (*mi, 1));
            g_array_append_val (hits, at);
            g_match_info_next (*mi, NULL);
          }
      }
    g_array_sort (hits, cmp_int64);
    for (guint i = 0; i < hits->len; i++)
      g_ptr_array_add (found, g_strdup (g_ptr_array_index (urls, g_array_index (hits, gint64, i) & 0xffff)));
    g_array_unref (hits);
  }

  for (guint i = 0; i < found->len && shots->len < MAX_SHOTS; i++)
    {
      g_autoptr (GString) url  = g_string_new (g_ptr_array_index (found, i));
      g_autofree char *down    = NULL;
      g_autofree char *usable  = NULL;
      gboolean         skipped = FALSE;

      g_string_replace (url, "&amp;", "&", 0);
      down = g_ascii_strdown (url->str, -1);
      for (guint k = 0; skip[k] != NULL; k++)
        if (strstr (down, skip[k]) != NULL)
          skipped = TRUE;
      if (skipped || g_str_has_prefix (down, "data:"))
        continue;

      /* a relative path is the repository's; a page of a file is the file */
      if (!g_str_has_prefix (down, "http://") && !g_str_has_prefix (down, "https://"))
        {
          const char      *rel  = url->str;
          g_autofree char *path = NULL;

          while (g_str_has_prefix (rel, "./"))
            rel += 2;
          path = *rel == '/' ? g_strdup (rel + 1)
                 : g_strcmp0 (dir, ".") == 0 ? g_strdup (rel)
                                             : g_build_filename (dir, rel, NULL);
          g_string_printf (url, RAW_URL, owner, repo, path);
        }
      else if (strstr (down, "github.com/") != NULL && strstr (down, "/blob/") != NULL)
        {
          g_string_replace (url, "/blob/", "/", 1);
          g_string_replace (url, "github.com/", "raw.githubusercontent.com/", 1);
          g_string_replace (url, "://www.raw.", "://raw.", 1);
        }

      usable = check_image (session, url->str, cancellable);
      if (usable != NULL)
        g_ptr_array_add (shots, g_steal_pointer (&usable));
    }
  return shots;
}

/* ------------------------------------------------------------------ */
/* the icon */

/* How much @path looks like the app's icon, given the names it may have
 * (the .desktop file's Icon=, the app's ID, the project's name). Below
 * ICON_MIN_SCORE, not enough. */
#define ICON_MIN_SCORE 20

static int
icon_score (const char        *path,
            const char *const *names,
            const char        *near)
{
  g_autofree char *down = g_ascii_strdown (path, -1);
  g_autofree char *stem = g_path_get_basename (down);
  const char      *dims = NULL;
  char            *dot  = NULL;
  gboolean         svg  = g_str_has_suffix (down, ".svg");
  int              score = 0;

  if (!svg && !g_str_has_suffix (down, ".png") && !g_str_has_suffix (down, ".webp") &&
      !g_str_has_suffix (down, ".jpg"))
    return -1;
  if (is_elsewhere (down) || strstr (down, "screenshot") != NULL || strstr (down, "banner") != NULL ||
      strstr (down, "social") != NULL || strstr (down, "preview") != NULL ||
      strstr (down, "favicon") != NULL || strstr (down, "symbolic") != NULL ||
      strstr (down, "tray") != NULL || strstr (down, "splash") != NULL)
    return -1;

  dot = strrchr (stem, '.');
  if (dot != NULL)
    *dot = '\0';
  if (g_str_has_suffix (stem, "@2x"))
    {
      stem[strlen (stem) - 3] = '\0';
      score += 2;
    }

  for (guint i = 0; names[i] != NULL; i++)
    {
      if (*names[i] == '\0')
        continue;
      if (g_strcmp0 (stem, names[i]) == 0)
        score += 50;
      else if (strstr (stem, names[i]) != NULL)
        score += 20;
    }
  if (g_strcmp0 (stem, "icon") == 0 || g_strcmp0 (stem, "app-icon") == 0 ||
      g_strcmp0 (stem, "appicon") == 0 || g_strcmp0 (stem, "app_icon") == 0)
    score += 18;
  else if (g_str_has_prefix (stem, "icon"))
    score += 12;
  else if (g_strcmp0 (stem, "logo") == 0)
    score += 12;
  if (strstr (down, "icons/") != NULL)
    score += 5;
  /* (a project's documentation shows its screens; its plugins and themes
   * have icons of their own) */
  if (g_str_has_prefix (down, "docs/") || strstr (down, "/docs/") != NULL)
    score -= 15;
  if (strstr (down, "plugin") != NULL || strstr (down, "theme") != NULL ||
      strstr (down, "/public/") != NULL || strstr (down, "/web/") != NULL)
    score -= 15;
  /* where the frameworks keep the app's icon: Tauri, Electron, the
   * freedesktop hierarchy */
  if (strstr (down, "src-tauri/icons/") != NULL || strstr (down, "build/icon") != NULL ||
      strstr (down, "share/icons/") != NULL || strstr (down, "hicolor/") != NULL)
    score += 15;
  /* near the app's own metainfo or .desktop file */
  if (near != NULL && *near != '\0' && g_str_has_prefix (down, near))
    score += 8;
  if (strstr (down, "hicolor/") != NULL || strstr (down, "/apps/") != NULL)
    score += 5;

  /* a size in its path: 256x256, 128x128@2x… */
  for (dims = down; *dims != '\0'; dims++)
    if (g_ascii_isdigit (*dims) && (dims == down || !g_ascii_isdigit (dims[-1])))
      {
        char  *end = NULL;
        gint64 n   = g_ascii_strtoll (dims, &end, 10);

        if (end != NULL && *end == 'x' && g_ascii_isdigit (end[1]))
          {
            score += n >= 128 && n <= 512 ? 10 : n > 512 ? 6 : n >= 64 ? 2 : -10;
            break;
          }
      }
  if (svg && score > 0)
    score += 12;
  return score;
}

/* Whether @url is an icon: a drawing, or a square-ish PNG (read from its
 * first bytes) of 48 pixels or more. The address to use, or NULL. */
static char *
check_icon (SoupSession  *session,
            const char   *url,
            GCancellable *cancellable)
{
  g_autoptr (SoupMessage) message = soup_message_new (SOUP_METHOD_GET, url);
  g_autoptr (GBytes) head         = NULL;
  const char *type                = NULL;
  const guchar *data              = NULL;
  gsize         size              = 0;
  guint         status            = 0;

  if (message == NULL)
    return NULL;
  soup_message_headers_append (soup_message_get_request_headers (message), "Range", "bytes=0-63");
  head = soup_session_send_and_read (session, message, cancellable, NULL);
  if (head == NULL)
    return NULL;
  status = soup_message_get_status (message);
  type   = soup_message_headers_get_content_type (soup_message_get_response_headers (message), NULL);
  if (status != SOUP_STATUS_OK && status != SOUP_STATUS_PARTIAL_CONTENT)
    return NULL;

  /* a file kept in Git LFS */
  if (type != NULL && g_str_has_prefix (type, "text/plain") &&
      g_str_has_prefix (url, "https://raw.githubusercontent.com/"))
    {
      g_autofree char *media = g_strconcat ("https://media.githubusercontent.com/media/",
                                            url + strlen ("https://raw.githubusercontent.com/"), NULL);

      return check_icon (session, media, cancellable);
    }
  if (type != NULL && g_str_has_prefix (type, "image/svg"))
    return g_strdup (url);

  data = g_bytes_get_data (head, &size);
  if (size >= 24 && memcmp (data, "\x89PNG", 4) == 0 && memcmp (data + 12, "IHDR", 4) == 0)
    {
      guint32 w = (guint32) data[16] << 24 | data[17] << 16 | data[18] << 8 | data[19];
      guint32 h = (guint32) data[20] << 24 | data[21] << 16 | data[22] << 8 | data[23];

      if (w >= 48 && h >= 48 && w * 5 <= h * 6 && h * 5 <= w * 6)
        return g_strdup (url);
    }
  return NULL;
}

/* the value of Icon= in a .desktop file */
static char *
desktop_icon (const char *text)
{
  g_auto (GStrv) lines = g_strsplit (text, "\n", -1);

  for (guint i = 0; lines[i] != NULL; i++)
    if (g_str_has_prefix (lines[i], "Icon="))
      return g_strstrip (g_strdup (lines[i] + 5));
  return NULL;
}

/* The app's icon: the file the repository's .desktop file names, or the
 * likeliest icon among its files, or its owner's picture when the owner is
 * the project (an organisation named after it) */
static char *
find_icon (SoupSession  *session,
           const char   *owner,
           const char   *repo,
           const char   *name,
           const char   *app_id,
           GPtrArray    *paths,
           GPtrArray    *shots,
           GCancellable *cancellable)
{
  g_autoptr (GPtrArray) names = g_ptr_array_new_with_free_func (g_free);
  g_autoptr (GArray) scored   = g_array_new (FALSE, FALSE, sizeof (gint64));
  g_autofree char *rdown      = g_ascii_strdown (repo, -1);
  g_autofree char *odown      = g_ascii_strdown (owner, -1);
  g_autofree char *near       = NULL;

  /* the names it may have (from a few .desktop files at most) */
  for (guint i = 0, read = 0; i < paths->len && read < 3; i++)
    {
      const char      *path = g_ptr_array_index (paths, i);
      g_autofree char *down = g_ascii_strdown (path, -1);

      if (g_str_has_suffix (down, ".desktop") && !is_elsewhere (down))
        {
          /* (the folder of the app's part of the repository: apps/desktop/) */
          if (near == NULL)
            {
              g_auto (GStrv) parts = g_strsplit (down, "/", -1);

              near = g_strv_length (parts) > 2 ? g_strdup_printf ("%s/%s/", parts[0], parts[1])
                     : g_strv_length (parts) == 2 ? g_strdup_printf ("%s/", parts[0])
                                                  : g_strdup ("");
            }
          g_autofree char *url  = (read++, raw_url (owner, repo, path));
          g_autoptr (GBytes) text = http_get (session, url, cancellable, NULL);
          g_autofree char *copy = text != NULL ? g_strndup (g_bytes_get_data (text, NULL), g_bytes_get_size (text)) : NULL;
          g_autofree char *icon = copy != NULL ? desktop_icon (copy) : NULL;

          if (icon != NULL && *icon != '\0' && strchr (icon, '/') == NULL)
            g_ptr_array_add (names, g_ascii_strdown (icon, -1));
        }
    }
  if (app_id != NULL)
    g_ptr_array_add (names, g_ascii_strdown (app_id, -1));
  g_ptr_array_add (names, g_strdup (rdown));
  if (name != NULL)
    g_ptr_array_add (names, g_strdup (name));
  g_ptr_array_add (names, NULL);

  for (guint i = 0; i < paths->len; i++)
    {
      int score = icon_score (g_ptr_array_index (paths, i), (const char *const *) names->pdata, near);

      if (score >= ICON_MIN_SCORE)
        {
          gint64 packed = ((gint64) (100000 - score) << 32) | i;

          g_array_append_val (scored, packed);
        }
    }
  g_array_sort (scored, cmp_int64);

  /* the best few, until one is an icon (not a screenshot) */
  for (guint i = 0, tried = 0; i < scored->len && tried < 8; i++)
    {
      const char      *path = g_ptr_array_index (paths, g_array_index (scored, gint64, i) & 0xffffffff);
      g_autofree char *url  = raw_url (owner, repo, path);
      gboolean         shot = FALSE;
      char            *ok   = NULL;

      for (guint k = 0; shots != NULL && k < shots->len; k++)
        if (g_strcmp0 (g_ptr_array_index (shots, k), url) == 0)
          shot = TRUE;
      if (shot)
        continue;
      tried++;
      ok = check_icon (session, url, cancellable);
      if (ok != NULL)
        return ok;
    }

  /* an organisation named after the project shows its logo as its picture */
  if (strstr (odown, rdown) != NULL || strstr (rdown, odown) != NULL)
    {
      g_autofree char *url = g_strdup_printf ("https://github.com/%s.png?size=256", owner);

      /* (square, PNG or JPEG) */
      return check_image_sized (session, url, 256, cancellable);
    }
  return NULL;
}

/* The screenshot addresses @metainfo names, the biggest picture of each */
static GPtrArray *
metainfo_shots (GBytes *metainfo)
{
  g_autoptr (AsMetadata) metadata = as_metadata_new ();
  GPtrArray   *urls               = g_ptr_array_new_with_free_func (g_free);
  AsComponent *component          = NULL;
  GPtrArray   *screenshots        = NULL;

  as_metadata_set_format_style (metadata, AS_FORMAT_STYLE_METAINFO);
  if (metainfo == NULL || !as_metadata_parse_bytes (metadata, metainfo, AS_FORMAT_KIND_XML, NULL))
    return urls;
  component = as_metadata_get_component (metadata);
  screenshots = component != NULL ? as_component_get_screenshots_all (component) : NULL;
  for (guint i = 0; screenshots != NULL && i < screenshots->len; i++)
    {
      GPtrArray  *images = as_screenshot_get_images_all (g_ptr_array_index (screenshots, i));
      const char *best   = NULL;
      guint       area   = 0;

      for (guint k = 0; images != NULL && k < images->len; k++)
        {
          AsImage *image = g_ptr_array_index (images, k);
          guint    a     = as_image_get_width (image) * as_image_get_height (image);

          if (best == NULL || as_image_get_kind (image) == AS_IMAGE_KIND_SOURCE || a > area)
            {
              best = as_image_get_url (image);
              area = a;
            }
        }
      if (best != NULL)
        g_ptr_array_add (urls, g_strdup (best));
    }
  return urls;
}

/* ------------------------------------------------------------------ */
/* fetching */

typedef struct
{
  GBytes *metainfo;  /* NULL: none */
  GStrv   shots;     /* the screenshots that load, NULL: none */
  char   *icon;      /* the icon, NULL: none */
  char   *title;     /* the name as the project spells it (ALCOM), NULL: none */
} Found;

static void
found_free (Found *found)
{
  g_clear_pointer (&found->metainfo, g_bytes_unref);
  g_strfreev (found->shots);
  g_free (found->icon);
  g_free (found->title);
  g_free (found);
}

/* Lookups that reach GitHub, at most BUDGET an hour whatever asks (the
 * search's results, pages): the cache answers the rest */
#define BUDGET 100

static gboolean
take_budget (void)
{
  static GMutex mutex;
  static gint64 window = 0;
  static guint  used   = 0;
  gint64        now    = g_get_monotonic_time ();
  gboolean      ok     = FALSE;

  g_mutex_lock (&mutex);
  if (window == 0 || now - window > (gint64) G_USEC_PER_SEC * 3600)
    {
      window = now;
      used   = 0;
    }
  ok = used < BUDGET;
  if (ok)
    used++;
  g_mutex_unlock (&mutex);
  return ok;
}

/* One lookup at a time on two threads: the search can ask for forty */
static GMutex slots_mutex;
static GCond  slots_cond;
static guint  slots_used = 0;

static void
slot_take (void)
{
  g_mutex_lock (&slots_mutex);
  while (slots_used >= 2)
    g_cond_wait (&slots_cond, &slots_mutex);
  slots_used++;
  g_mutex_unlock (&slots_mutex);
}

static void
slot_give (void)
{
  g_mutex_lock (&slots_mutex);
  slots_used--;
  g_cond_signal (&slots_cond);
  g_mutex_unlock (&slots_mutex);
}

/* The repository's file paths through git: a clone of its newest commit's
 * folders and names only (--filter=blob:none, no file contents), which
 * works whatever its size and is not GitHub's rate-limited API. NULL when
 * git is not there or the clone fails. */
static GPtrArray *
git_paths (const char   *owner,
           const char   *repo,
           GCancellable *cancellable)
{
  g_autofree char *git    = g_find_program_in_path ("git");
  g_autofree char *tmp    = NULL;
  g_autofree char *url    = NULL;
  g_autofree char *output = NULL;
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GSubprocess) clone            = NULL;
  g_autoptr (GSubprocess) list             = NULL;
  GPtrArray *paths                         = NULL;

  if (git == NULL)
    return NULL;
  tmp = g_dir_make_tmp ("flamingo-store-tree-XXXXXX", NULL);
  if (tmp == NULL)
    return NULL;
  url = g_strdup_printf ("https://github.com/%s/%s.git", owner, repo);

  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
  /* (never a password prompt for a repository that is gone or private) */
  g_subprocess_launcher_setenv (launcher, "GIT_TERMINAL_PROMPT", "0", TRUE);
  g_subprocess_launcher_setenv (launcher, "GIT_ASKPASS", "true", TRUE);
  clone = g_subprocess_launcher_spawn (launcher, NULL, git, "clone", "--quiet", "--depth", "1",
                                       "--filter=blob:none", "--no-checkout", "--single-branch",
                                       url, tmp, NULL);
  if (clone != NULL && g_subprocess_wait_check (clone, cancellable, NULL))
    {
      g_autoptr (GSubprocessLauncher) lister = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                                          G_SUBPROCESS_FLAGS_STDERR_SILENCE);

      list = g_subprocess_launcher_spawn (lister, NULL, git, "-C", tmp, "ls-tree", "-r", "--name-only",
                                          "-z", "HEAD", NULL);
      if (list != NULL && g_subprocess_communicate_utf8 (list, NULL, cancellable, &output, NULL, NULL) &&
          g_subprocess_get_successful (list) && output != NULL)
        {
          paths = g_ptr_array_new_with_free_func (g_free);
          /* (NUL between names, -z: any name as it is) */
          for (const char *p = output; *p != '\0'; p += strlen (p) + 1)
            g_ptr_array_add (paths, g_strdup (p));
        }
    }
  else if (clone != NULL)
    g_subprocess_force_exit (clone);

  /* the clone was only for its list: it goes (the app's own folder in /tmp) */
  {
    g_autoptr (GFile) folder = g_file_new_for_path (tmp);

    remove_tree (folder);
  }
  return paths;
}

/* What the repository has, from the cache or GitHub: NULL for nothing */
/* The name as the project spells it (ALCOM for alcom): from the names its
 * .desktop files, tauri.conf.json or package.json give (Name=,
 * "productName"), when one has the same letters as @name and capitals of
 * its own. NULL for none. */
static char *
project_spelling (SoupSession  *session,
                  const char   *owner,
                  const char   *repo,
                  const char   *name,
                  GPtrArray    *paths,
                  GCancellable *cancellable)
{
  g_autoptr (GPtrArray) files = g_ptr_array_new ();
  g_autoptr (GRegex) product  = g_regex_new ("\"productName\"\\s*:\\s*\"([^\"]+)\"", 0, 0, NULL);
  g_autoptr (GRegex) desktop  = g_regex_new ("^Name=(.+)$", G_REGEX_MULTILINE, 0, NULL);

  for (guint i = 0; i < paths->len; i++)
    {
      const char      *path = g_ptr_array_index (paths, i);
      g_autofree char *down = g_ascii_strdown (path, -1);
      g_autofree char *base = g_path_get_basename (down);

      if (is_elsewhere (down))
        continue;
      if (g_str_has_suffix (base, ".desktop") || g_str_has_suffix (base, ".desktop.in") ||
          g_strcmp0 (base, "tauri.conf.json") == 0 || g_strcmp0 (base, "package.json") == 0)
        g_ptr_array_add (files, (gpointer) path);
    }

  /* (the shallowest first: the project's own, not a part's) */
  for (guint depth = 0; depth < 4; depth++)
    for (guint i = 0, fetched = 0; i < files->len && fetched < 6; i++)
      {
        const char      *path  = g_ptr_array_index (files, i);
        guint            slashes = 0;
        g_autofree char *url   = NULL;
        g_autoptr (GBytes) bytes = NULL;
        g_autofree char *text  = NULL;
        g_autoptr (GMatchInfo) m = NULL;
        GRegex          *re    = NULL;

        for (const char *c = path; *c != '\0'; c++)
          slashes += *c == '/';
        if (slashes != depth)
          continue;
        fetched++;
        url   = raw_url (owner, repo, path);
        bytes = http_get (session, url, cancellable, NULL);
        if (bytes == NULL)
          continue;
        text = g_strndup (g_bytes_get_data (bytes, NULL), MIN (g_bytes_get_size (bytes), 256 * 1024));
        re   = strstr (path, ".desktop") != NULL ? desktop : product;
        g_regex_match (re, text, 0, &m);
        while (g_match_info_matches (m))
          {
            g_autofree char *candidate = g_match_info_fetch (m, 1);
            g_autofree char *spelled   = bz_pacman_spelled_as (name, g_strstrip (candidate));

            if (spelled != NULL)
              return g_steal_pointer (&spelled);
            g_match_info_next (m, NULL);
          }
      }
  return NULL;
}

static void
fetch_thread_real (GTask        *task,
                   gpointer      source_object,
                   gpointer      task_data,
                   GCancellable *cancellable)
{
  char           **info              = task_data;   /* owner, repo, name */
  g_autoptr (GError) local_error     = NULL;
  g_autoptr (SoupSession) session    = NULL;
  g_autoptr (GBytes) tree            = NULL;
  g_autoptr (GBytes) metainfo        = NULL;
  g_autoptr (GPtrArray) paths        = NULL;
  g_autoptr (GPtrArray) wanted       = NULL;
  g_autoptr (GPtrArray) shots        = NULL;
  g_autofree char *dir               = NULL;
  g_autofree char *cached            = NULL;
  g_autofree char *cached_shots      = NULL;
  g_autofree char *none              = NULL;
  g_autofree char *cached_icon       = NULL;
  g_autofree char *cached_title      = NULL;
  g_autofree char *title             = NULL;
  g_autofree char *icon              = NULL;
  g_autofree char *tree_url          = NULL;
  g_autofree char *best              = NULL;
  int              best_score        = -1;
  GStatBuf         st                = { 0 };
  gint64           now               = g_get_real_time () / G_USEC_PER_SEC;
  Found           *found             = NULL;

  /* (-2: what earlier builds kept had no icon) */
  dir          = g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "upstream-4", NULL);
  /* (the last versions' picks, before banners were told apart and names
   * spelled: once) */
  {
    static gsize old_gone = 0;

    if (g_once_init_enter (&old_gone))
      {
        for (const char *const *name = (const char *const[]) { "upstream-2", "upstream-3", NULL }; *name != NULL; name++)
          {
            g_autoptr (GFile) old = g_file_new_build_filename (g_get_user_cache_dir (), APPLICATION_ID, *name, NULL);

            remove_tree (old);
          }
        g_once_init_leave (&old_gone, 1);
      }
  }
  cached       = g_strdup_printf ("%s/%s--%s.xml", dir, info[0], info[1]);
  cached_shots = g_strdup_printf ("%s/%s--%s.shots", dir, info[0], info[1]);
  none         = g_strdup_printf ("%s/%s--%s.none", dir, info[0], info[1]);
  cached_icon  = g_strdup_printf ("%s/%s--%s.icon", dir, info[0], info[1]);
  cached_title = g_strdup_printf ("%s/%s--%s.title", dir, info[0], info[1]);

  if (g_stat (none, &st) == 0 && now - st.st_mtime < KEEP_FOR)
    {
      g_task_return_pointer (task, NULL, NULL);
      return;
    }
  if (g_stat (cached_shots, &st) == 0 && now - st.st_mtime < KEEP_FOR &&
      g_file_test (cached_icon, G_FILE_TEST_EXISTS))
    {
      g_autofree char *xml   = NULL;
      g_autofree char *lines = NULL;
      gsize            len   = 0;

      found = g_new0 (Found, 1);
      if (g_file_get_contents (cached, &xml, &len, NULL))
        found->metainfo = g_bytes_new_take (g_steal_pointer (&xml), len);
      if (g_file_get_contents (cached_shots, &lines, NULL, NULL) && *g_strstrip (lines) != '\0')
        found->shots = g_strsplit (lines, "\n", -1);
      if (g_file_get_contents (cached_icon, &found->icon, NULL, NULL) && *g_strstrip (found->icon) == '\0')
        g_clear_pointer (&found->icon, g_free);
      if (g_file_get_contents (cached_title, &found->title, NULL, NULL) && *g_strstrip (found->title) == '\0')
        g_clear_pointer (&found->title, g_free);
      g_task_return_pointer (task, found, (GDestroyNotify) found_free);
      return;
    }
  g_mkdir_with_parents (dir, 0755);

  session = soup_session_new ();
  soup_session_set_user_agent (session, "Flamingo-Store");
  soup_session_set_timeout (session, 20);

  if (!take_budget ())
    {
      g_debug ("%s/%s: the hour's lookups are spent", info[0], info[1]);
      g_task_return_pointer (task, NULL, NULL);
      return;
    }

  /* the list of its files: through git, which GitHub does not count, or
   * else its API (60 an hour) */
  paths = git_paths (info[0], info[1], cancellable);
  if (paths == NULL)
    {
      tree_url = g_strdup_printf (TREE_URL, info[0], info[1]);
      tree     = http_get (session, tree_url, cancellable, &local_error);
      if (tree == NULL)
        {
          /* (not kept: it may answer next time, when it was the hour's limit) */
          g_debug ("%s/%s: %s", info[0], info[1], local_error->message);
          g_task_return_pointer (task, NULL, NULL);
          return;
        }
      paths = tree_paths (tree);
    }

  for (guint i = 0; i < paths->len; i++)
    {
      const char *path  = g_ptr_array_index (paths, i);
      int         score = score_path (path, info[1], info[2]);

      if (score > best_score)
        {
          g_free (best);
          best       = g_strdup (path);
          best_score = score;
        }
    }
  if (best != NULL)
    {
      g_autofree char *url = raw_url (info[0], info[1], best);

      metainfo = http_get (session, url, cancellable, &local_error);
      if (metainfo == NULL)
        g_debug ("%s: %s", url, local_error->message);
    }

  /* the metainfo's screenshots that load, found again when they moved;
   * the README's pictures when none do */
  shots  = g_ptr_array_new_with_free_func (g_free);
  wanted = metainfo_shots (metainfo);
  for (guint i = 0; i < wanted->len && shots->len < MAX_SHOTS; i++)
    {
      const char *url = g_ptr_array_index (wanted, i);
      char       *ok  = check_image (session, url, cancellable);

      if (ok == NULL)
        ok = find_moved (session, info[0], info[1], url, paths, cancellable);
      if (ok != NULL)
        g_ptr_array_add (shots, ok);
      else
        g_debug ("%s does not load", url);
    }
  if (shots->len == 0)
    {
      g_ptr_array_unref (shots);
      shots = readme_images (session, info[0], info[1], paths, cancellable);
    }

  {
    g_autoptr (AsMetadata) metadata = as_metadata_new ();
    AsComponent *component          = NULL;

    as_metadata_set_format_style (metadata, AS_FORMAT_STYLE_METAINFO);
    if (metainfo != NULL && as_metadata_parse_bytes (metadata, metainfo, AS_FORMAT_KIND_XML, NULL))
      component = as_metadata_get_component (metadata);
    icon = find_icon (session, info[0], info[1], info[2],
                      component != NULL ? as_component_get_id (component) : NULL,
                      paths, shots, cancellable);
  }

  /* (its name's spelling, which its metainfo gives when it has one) */
  if (metainfo == NULL)
    title = project_spelling (session, info[0], info[1], info[2], paths, cancellable);

  if (metainfo == NULL && shots->len == 0 && icon == NULL && title == NULL)
    {
      g_file_set_contents (none, "", 0, NULL);
      g_task_return_pointer (task, NULL, NULL);
      return;
    }

  found = g_new0 (Found, 1);
  if (metainfo != NULL)
    {
      g_file_set_contents (cached, g_bytes_get_data (metainfo, NULL), g_bytes_get_size (metainfo), NULL);
      found->metainfo = g_steal_pointer (&metainfo);
    }
  else
    g_unlink (cached);
  g_ptr_array_add (shots, NULL);
  {
    g_autofree char *lines = g_strjoinv ("\n", (char **) shots->pdata);

    g_file_set_contents (cached_shots, lines, -1, NULL);
  }
  if (shots->len > 1)
    found->shots = (GStrv) g_ptr_array_free (g_steal_pointer (&shots), FALSE);
  g_file_set_contents (cached_icon, icon != NULL ? icon : "", -1, NULL);
  found->icon = g_steal_pointer (&icon);
  g_file_set_contents (cached_title, title != NULL ? title : "", -1, NULL);
  found->title = g_steal_pointer (&title);
  g_unlink (none);
  g_task_return_pointer (task, found, (GDestroyNotify) found_free);
}

/* the screenshots that load, in the entry's own cache folder */
static void
set_screenshots (BzEntry *entry,
                 GStrv    shots)
{
  g_autoptr (GListStore) paintables = g_list_store_new (BZ_TYPE_ASYNC_TEXTURE);
  g_autoptr (GListStore) captions   = g_list_store_new (GTK_TYPE_STRING_OBJECT);
  g_autofree char *module_dir       = bz_dup_module_dir ();

  for (guint i = 0; shots != NULL && shots[i] != NULL && *shots[i] != '\0'; i++)
    {
      g_autofree char *hash            = g_compute_checksum_for_string (G_CHECKSUM_MD5, shots[i], -1);
      g_autofree char *name            = g_strdup_printf ("upstream-screenshot-%s.png", hash);
      g_autoptr (GFile) source         = g_file_new_for_uri (shots[i]);
      g_autoptr (GFile) cache_into     = g_file_new_build_filename (
          module_dir, bz_entry_get_unique_id_checksum (entry), name, NULL);
      g_autoptr (BzAsyncTexture) image = bz_async_texture_new_lazy (source, cache_into);
      g_autoptr (GtkStringObject) none = gtk_string_object_new ("");

      g_list_store_append (paintables, image);
      g_list_store_append (captions, none);
    }
  /* the search's tiles show the thumbnail: the first screenshot that
   * loads (not the metainfo's own, which may not) */
  {
    g_autoptr (BzAsyncTexture) thumbnail = NULL;

    if (shots != NULL && shots[0] != NULL && *shots[0] != '\0')
      {
        g_autofree char *hash        = g_compute_checksum_for_string (G_CHECKSUM_MD5, shots[0], -1);
        g_autofree char *name        = g_strdup_printf ("upstream-thumbnail-%s.png", hash);
        g_autoptr (GFile) source     = g_file_new_for_uri (shots[0]);
        g_autoptr (GFile) cache_into = g_file_new_build_filename (
            module_dir, bz_entry_get_unique_id_checksum (entry), name, NULL);

        thumbnail = bz_async_texture_new_lazy (source, cache_into);
      }
    g_object_set (entry, "thumbnail-paintable", thumbnail, NULL);
  }

  g_object_set (entry,
                "screenshot-paintables", g_list_model_get_n_items (G_LIST_MODEL (paintables)) > 0 ? paintables : NULL,
                "screenshot-captions", g_list_model_get_n_items (G_LIST_MODEL (captions)) > 0 ? captions : NULL,
                NULL);
}

/* who asked: the group to name, the cache to keep it in */
typedef struct
{
  GWeakRef             group;
  BzEntryCacheManager *cache;
} Owners;

static void
owners_free (Owners *owners)
{
  g_weak_ref_clear (&owners->group);
  g_clear_object (&owners->cache);
  g_free (owners);
}

static void
fetch_thread (GTask        *task,
              gpointer      source_object,
              gpointer      task_data,
              GCancellable *cancellable)
{
  slot_take ();
  fetch_thread_real (task, source_object, task_data, cancellable);
  slot_give ();
}

static void
fetched_cb (GObject      *object,
            GAsyncResult *result,
            gpointer      user_data)
{
  BzEntry *entry                    = BZ_ENTRY (object);
  Owners  *owners                   = user_data;
  g_autoptr (BzEntryGroup) group    = g_weak_ref_get (&owners->group);
  g_autoptr (BzEntryCacheManager) cache = owners->cache != NULL ? g_object_ref (owners->cache) : NULL;
  g_autoptr (GError) local_error    = NULL;
  Found           *found            = NULL;

  owners_free (owners);

  found = g_task_propagate_pointer (G_TASK (result), NULL);
  g_debug ("%s (%p): %s, %s, %u screenshots", bz_entry_get_id (entry), entry,
           found != NULL && found->metainfo != NULL ? "metainfo" : "no metainfo",
           found != NULL && found->icon != NULL ? "icon" : "no icon",
           found != NULL && found->shots != NULL ? g_strv_length (found->shots) : 0);
  if (found == NULL)
    return;

  if (found->metainfo != NULL)
    {
      g_autoptr (AsMetadata) metadata = as_metadata_new ();
      AsComponent     *component      = NULL;
      g_autofree char *module_dir     = NULL;

      as_metadata_set_format_style (metadata, AS_FORMAT_STYLE_METAINFO);
      if (as_metadata_parse_bytes (metadata, found->metainfo, AS_FORMAT_KIND_XML, &local_error))
        component = as_metadata_get_component (metadata);
      else
        g_debug ("%s: %s", bz_entry_get_id (entry), local_error->message);

      /* (its own name, ID and kind stay: the groups know it by them) */
      module_dir = bz_dup_module_dir ();
      if (component != NULL &&
          !bz_appstream_parser_populate_entry (entry, component, "", BZ_PACMAN_AUR_REPO, module_dir,
                                               bz_entry_get_unique_id_checksum (entry),
                                               bz_entry_get_id (entry),
                                               BZ_ENTRY_KIND_APPLICATION, &local_error))
        g_debug ("%s: %s", bz_entry_get_id (entry), local_error->message);

      /* its project's name, for its page and its tile */
      if (component != NULL && as_component_get_name (component) != NULL)
        {
          const char *title = as_component_get_name (component);

          g_object_set (entry, "title", title, NULL);
          if (group != NULL)
            bz_entry_group_set_title (group, title);
          bz_upstream_spelling_keep (bz_entry_get_id (entry), title);
        }
    }

  /* its name as its project spells it, when no metainfo named it */
  if (found->title != NULL && (found->metainfo == NULL))
    {
      g_object_set (entry, "title", found->title, NULL);
      if (group != NULL)
        bz_entry_group_set_title (group, found->title);
      bz_upstream_spelling_keep (bz_entry_get_id (entry), found->title);
    }

  /* (it comes before the AUR's packages its project told nothing of) */
  if (group != NULL && (found->metainfo != NULL || found->icon != NULL))
    bz_entry_group_set_has_metadata (group, TRUE);

  /* what the metainfo names, but only what loads */
  set_screenshots (entry, found->shots);
  /* (search shows it among those with a thumbnail now) */
  if (group != NULL && found->shots != NULL && found->shots[0] != NULL)
    bz_entry_group_set_has_thumbnail (group, TRUE);

  /* the icon, when the metainfo gave none */
  if (found->icon != NULL && bz_entry_get_icon_paintable (entry) == NULL)
    {
      g_autofree char *module_dir      = bz_dup_module_dir ();
      g_autofree char *hash            = g_compute_checksum_for_string (G_CHECKSUM_MD5, found->icon, -1);
      g_autofree char *name            = g_strdup_printf ("upstream-icon-%s.png", hash);
      g_autoptr (GFile) source         = g_file_new_for_uri (found->icon);
      g_autoptr (GFile) cache_into     = g_file_new_build_filename (
          module_dir, bz_entry_get_unique_id_checksum (entry), name, NULL);
      g_autoptr (BzAsyncTexture) image = bz_async_texture_new_lazy (source, cache_into);

      g_object_set (entry, "icon-paintable", image, NULL);
    }
  found_free (found);

  /* kept, so the copies the cache hands out later have it too */
  if (cache != NULL && !bz_entry_is_holding (entry))
    dex_future_disown (bz_entry_cache_manager_add (cache, entry));
}

static GMutex      spelling_mutex;
static GHashTable *spellings = NULL;   /* id -> title */

static char *
spellings_path (void)
{
  return g_build_filename (g_get_user_cache_dir (), APPLICATION_ID, "spellings", NULL);
}

/* (read once, the first time one is asked for; under the mutex) */
static void
spellings_load (void)
{
  g_autofree char *path     = NULL;
  g_autofree char *contents = NULL;
  g_auto (GStrv) lines      = NULL;

  if (spellings != NULL)
    return;
  spellings = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  path      = spellings_path ();
  if (!g_file_get_contents (path, &contents, NULL, NULL))
    return;
  lines = g_strsplit (contents, "\n", -1);
  for (guint i = 0; lines[i] != NULL; i++)
    {
      char *tab = strchr (lines[i], '\t');

      if (tab == NULL || tab == lines[i] || tab[1] == '\0')
        continue;
      *tab = '\0';
      g_hash_table_replace (spellings, g_strdup (lines[i]), g_strdup (tab + 1));
    }
}

char *
bz_upstream_spelling_lookup (const char *id)
{
  char *title = NULL;

  if (id == NULL)
    return NULL;
  g_mutex_lock (&spelling_mutex);
  spellings_load ();
  title = g_strdup (g_hash_table_lookup (spellings, id));
  g_mutex_unlock (&spelling_mutex);
  return title;
}

void
bz_upstream_spelling_keep (const char *id,
                           const char *title)
{
  g_autoptr (GString) out = NULL;
  g_autofree char *path   = NULL;
  g_autofree char *dir    = NULL;
  GHashTableIter   iter;
  gpointer         key    = NULL;
  gpointer         value  = NULL;

  if (id == NULL || title == NULL || *title == '\0' || strchr (title, '\n') != NULL || strchr (title, '\t') != NULL)
    return;
  g_mutex_lock (&spelling_mutex);
  spellings_load ();
  if (g_strcmp0 (g_hash_table_lookup (spellings, id), title) == 0)
    {
      g_mutex_unlock (&spelling_mutex);
      return;
    }
  g_hash_table_replace (spellings, g_strdup (id), g_strdup (title));
  out = g_string_new (NULL);
  g_hash_table_iter_init (&iter, spellings);
  while (g_hash_table_iter_next (&iter, &key, &value))
    g_string_append_printf (out, "%s\t%s\n", (const char *) key, (const char *) value);
  g_mutex_unlock (&spelling_mutex);

  path = spellings_path ();
  dir  = g_path_get_dirname (path);
  g_mkdir_with_parents (dir, 0755);
  g_file_set_contents (path, out->str, out->len, NULL);
}

void
bz_upstream_spelling_apply (BzEntryGroup *group)
{
  g_autofree char *title = NULL;

  if (!bz_entry_group_is_aur_only (group))
    return;
  title = bz_upstream_spelling_lookup (bz_entry_group_get_id (group));
  if (title != NULL)
    bz_entry_group_set_title (group, title);
}

void
bz_upstream_metainfo_fill (BzPacmanEntry       *entry,
                           BzEntryGroup        *group,
                           BzEntryCacheManager *cache)
{
  Owners *owners = NULL;
  g_autoptr (GTask) task = NULL;
  g_autofree char *owner = NULL;
  g_autofree char *repo  = NULL;
  const char      *name  = NULL;
  char           **info  = NULL;

  g_return_if_fail (BZ_IS_PACMAN_ENTRY (entry));

  if (g_object_get_data (G_OBJECT (entry), DATA_KEY) != NULL)
    return;
  g_object_set_data (G_OBJECT (entry), DATA_KEY, GINT_TO_POINTER (TRUE));

  /* only a package no catalogue knows: its ID is its own name then,
   * without the variant's suffix */
  name = bz_pacman_entry_get_name (entry);
  {
    g_autofree char *plain = bz_pacman_strip_variant (name);

    if (g_strcmp0 (bz_entry_get_id (BZ_ENTRY (entry)), plain) != 0)
      return;
  }
  if (!parse_github (bz_entry_get_url (BZ_ENTRY (entry)), &owner, &repo))
    return;

  info    = g_new0 (char *, 4);
  info[0] = g_steal_pointer (&owner);
  info[1] = g_steal_pointer (&repo);
  {
    /* its name without the AUR's -bin, -git… */
    char *plain = g_ascii_strdown (name, -1);

    for (const char *const *suffix = (const char *const[]) { "-bin", "-git", "-appimage", "-nightly", "-beta", NULL };
         *suffix != NULL; suffix++)
      if (g_str_has_suffix (plain, *suffix))
        plain[strlen (plain) - strlen (*suffix)] = '\0';
    info[2] = plain;
  }

  owners = g_new0 (Owners, 1);
  g_weak_ref_init (&owners->group, group);
  owners->cache = cache != NULL ? g_object_ref (cache) : NULL;
  task          = g_task_new (entry, NULL, fetched_cb, owners);
  g_task_set_task_data (task, info, (GDestroyNotify) g_strfreev);
  g_task_run_in_thread (task, fetch_thread);
}

/* End of bz-upstream-metainfo.c */
