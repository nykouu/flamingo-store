/* bz-appimage-update.c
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
 * AppImages' updates, as the AppImage specification has them: an AppImage
 * names where its updates are in its .upd_info section ("zsync|URL", or
 * "gh-releases-zsync|owner|repo|tag|file pattern": a GitHub release's
 * .zsync file). The .zsync file's header says the newest build's SHA-1,
 * name and address: an update is there when that SHA-1 is not the
 * installed file's. Releases that name .zsync files but publish none
 * (common) are read by their AppImage itself: GitHub says its SHA-256. The
 * new build is fetched whole (no zsync delta), its checksum checked, and
 * put in place of the old one.
 */

#include "config.h"

#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <json-glib/json-glib.h>
#include <string.h>

#include "bz-appimage-update.h"

#define ZSYNC_HEADER_MAX (64 * 1024)
#define SHA1_CACHE_MAX   64

void
bz_appimage_update_free (BzAppImageUpdate *update)
{
  if (update == NULL)
    return;
  g_free (update->url);
  g_free (update->sha1);
  g_free (update->sha256);
  g_free (update->filename);
  g_free (update);
}

/* ------------------------------------------------------------------ */
/* the update information */

static guint64
read_uint (const guint8 *p,
           guint         size,
           gboolean      big)
{
  guint64 v = 0;

  for (guint i = 0; i < size; i++)
    v |= (guint64) p[big ? size - 1 - i : i] << (8 * i);
  return v;
}

/* The AppImage's .upd_info section, trimmed: NULL when it has none, or an
 * empty one */
char *
bz_appimage_update_info (const char *path)
{
  g_autoptr (GMappedFile) mapped = NULL;
  const guint8 *d                = NULL;
  gsize         len              = 0;
  gboolean      wide             = FALSE;
  gboolean      big              = FALSE;
  guint64       shoff            = 0;
  guint         shentsize        = 0;
  guint         shnum            = 0;
  guint         shstrndx         = 0;
  guint64       str_off          = 0;
  guint64       str_size         = 0;

  mapped = g_mapped_file_new (path, FALSE, NULL);
  if (mapped == NULL)
    return NULL;
  d   = (const guint8 *) g_mapped_file_get_contents (mapped);
  len = g_mapped_file_get_length (mapped);
  if (len < 64 || memcmp (d, "\177ELF", 4) != 0)
    return NULL;
  wide = d[4] == 2;
  big  = d[5] == 2;

#define U(off, size) read_uint (d + (off), (size), big)
  if (wide)
    {
      shoff     = U (0x28, 8);
      shentsize = U (0x3A, 2);
      shnum     = U (0x3C, 2);
      shstrndx  = U (0x3E, 2);
    }
  else
    {
      shoff     = U (0x20, 4);
      shentsize = U (0x2E, 2);
      shnum     = U (0x30, 2);
      shstrndx  = U (0x32, 2);
    }
  if (shentsize < (wide ? 64u : 40u) || shstrndx >= shnum ||
      shoff > len || (guint64) shnum * shentsize > len - shoff)
    return NULL;

  /* a section's name (its offset in the names), start and size */
#define SECTION(i, name, off, size)                              \
  G_STMT_START                                                   \
  {                                                              \
    const guint64 _h = shoff + (guint64) (i) * shentsize;        \
    name             = U (_h, 4);                                \
    off              = wide ? U (_h + 0x18, 8) : U (_h + 0x10, 4); \
    size             = wide ? U (_h + 0x20, 8) : U (_h + 0x14, 4); \
  }                                                              \
  G_STMT_END

  {
    guint64 name = 0;

    SECTION (shstrndx, name, str_off, str_size);
    (void) name;
  }
  if (str_off > len || str_size > len - str_off)
    return NULL;

  for (guint i = 0; i < shnum; i++)
    {
      guint64 name = 0, off = 0, size = 0;

      SECTION (i, name, off, size);
      if (name >= str_size || str_size - name < sizeof ".upd_info" || off > len || size > len - off)
        continue;
      if (memcmp (d + str_off + name, ".upd_info", sizeof ".upd_info") == 0)
        {
          g_autofree char *info = g_strndup ((const char *) d + off, size);

          g_strstrip (info);
          return *info != '\0' ? g_steal_pointer (&info) : NULL;
        }
    }
#undef SECTION
#undef U
  return NULL;
}

/* ------------------------------------------------------------------ */
/* the .zsync file */

/* The newest build, from the header of its .zsync file at @zsync_url
 * ("Filename:", "SHA-1:", "URL:" (relative to the .zsync file) and
 * "Length:", up to the blank line) */
gboolean
bz_appimage_parse_zsync (const char        *header,
                         gsize              len,
                         const char        *zsync_url,
                         BzAppImageUpdate **out)
{
  g_autoptr (BzAppImageUpdate) update = g_new0 (BzAppImageUpdate, 1);
  g_autofree char *url                = NULL;
  const char      *end                = header + len;

  for (const char *line = header; line < end;)
    {
      const char *nl  = memchr (line, '\n', end - line);
      gsize       n   = nl != NULL ? (gsize) (nl - line) : (gsize) (end - line);
      g_autofree char *copy = g_strndup (line, n);
      char            *colon = NULL;

      g_strchomp (copy);
      if (*copy == '\0')
        break;
      colon = strchr (copy, ':');
      if (colon != NULL)
        {
          const char *value = colon + 1;

          *colon = '\0';
          while (*value == ' ')
            value++;
          if (g_ascii_strcasecmp (copy, "Filename") == 0)
            g_set_str (&update->filename, value);
          else if (g_ascii_strcasecmp (copy, "SHA-1") == 0)
            update->sha1 = g_ascii_strdown (value, -1);
          else if (g_ascii_strcasecmp (copy, "URL") == 0)
            g_set_str (&url, value);
          else if (g_ascii_strcasecmp (copy, "Length") == 0)
            update->length = g_ascii_strtoull (value, NULL, 10);
        }
      if (nl == NULL)
        break;
      line = nl + 1;
    }
  if (update->sha1 == NULL || strlen (update->sha1) != 40)
    return FALSE;
  if (url == NULL)
    url = g_strdup (update->filename);
  if (url == NULL)
    return FALSE;
  update->url = g_uri_resolve_relative (zsync_url, url, G_URI_FLAGS_NONE, NULL);
  if (update->url == NULL || !g_str_has_prefix (update->url, "https://"))
    return FALSE;
  /* (a name with no folder in it: it becomes a file name here) */
  if (update->filename != NULL &&
      (strchr (update->filename, '/') != NULL || g_str_has_prefix (update->filename, ".")))
    g_clear_pointer (&update->filename, g_free);
  *out = g_steal_pointer (&update);
  return TRUE;
}

static GBytes *
fetch (SoupSession  *session,
       const char   *url,
       const char   *accept,
       gsize         max,
       GCancellable *cancellable,
       GError      **error)
{
  g_autoptr (SoupMessage) message = NULL;
  g_autoptr (GInputStream) stream = NULL;
  g_autoptr (GByteArray) body     = g_byte_array_new ();
  guint8 buf[16384];

  message = soup_message_new (SOUP_METHOD_GET, url);
  if (message == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, _ ("Not an address: %s"), url);
      return NULL;
    }
  if (accept != NULL)
    soup_message_headers_replace (soup_message_get_request_headers (message), "Accept", accept);
  stream = soup_session_send (session, message, cancellable, error);
  if (stream == NULL)
    return NULL;
  if (!SOUP_STATUS_IS_SUCCESSFUL (soup_message_get_status (message)))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("%s answered %u"), url,
                   soup_message_get_status (message));
      return NULL;
    }
  while (body->len < max)
    {
      gssize n = g_input_stream_read (stream, buf, MIN (sizeof buf, max - body->len), cancellable, error);

      if (n < 0)
        return NULL;
      if (n == 0)
        break;
      g_byte_array_append (body, buf, n);
      /* (a .zsync file's header ends at its first blank line) */
      if (max == ZSYNC_HEADER_MAX && g_strstr_len ((const char *) body->data, body->len, "\n\n") != NULL)
        break;
    }
  g_input_stream_close (stream, NULL, NULL);
  return g_byte_array_free_to_bytes (g_steal_pointer (&body));
}

/* The asset of a GitHub release (@tag: one, or "latest", or "latest-pre"
 * for the newest with prereleases) whose name matches @pattern: its
 * address, name and checksum ("sha256:…", when GitHub says it) */
static JsonObject *
release_asset (JsonNode   *root,
               const char *pattern)
{
  g_autoptr (GPatternSpec) match = g_pattern_spec_new (pattern);
  JsonArray *releases            = NULL;

  /* (a list: the newest first; one release otherwise) */
  if (root != NULL && JSON_NODE_HOLDS_ARRAY (root))
    releases = json_node_get_array (root);
  for (guint r = 0; root != NULL && r < (releases != NULL ? json_array_get_length (releases) : 1); r++)
    {
      JsonObject *release = releases != NULL ? json_array_get_object_element (releases, r)
                                             : (JSON_NODE_HOLDS_OBJECT (root) ? json_node_get_object (root) : NULL);
      JsonArray  *assets  = NULL;

      if (release == NULL || !json_object_has_member (release, "assets"))
        continue;
      if (json_object_get_boolean_member_with_default (release, "draft", FALSE))
        continue;
      assets = json_object_get_array_member (release, "assets");
      for (guint i = 0; assets != NULL && i < json_array_get_length (assets); i++)
        {
          JsonObject *asset = json_array_get_object_element (assets, i);
          const char *name  = json_object_get_string_member_with_default (asset, "name", "");

          if (json_object_get_string_member_with_default (asset, "browser_download_url", NULL) != NULL &&
              g_pattern_spec_match_string (match, name))
            return asset;
        }
    }
  return NULL;
}

/* Where the newest build is told: the .zsync file's address (returned), or,
 * for a release that has no .zsync file, its AppImage itself (*@direct) */
static char *
zsync_url (SoupSession       *session,
           const char        *info,
           BzAppImageUpdate **direct,
           GCancellable      *cancellable,
           GError           **error)
{
  g_auto (GStrv) parts = g_strsplit (info, "|", -1);
  guint n              = g_strv_length (parts);

  if (n == 2 && g_strcmp0 (parts[0], "zsync") == 0)
    return g_strdup (parts[1]);

  if (n == 5 && g_strcmp0 (parts[0], "gh-releases-zsync") == 0)
    {
      g_autofree char *api           = NULL;
      g_autoptr (GBytes) body        = NULL;
      g_autoptr (JsonParser) parser  = json_parser_new ();
      JsonObject *asset              = NULL;
      gboolean    pre                = g_strcmp0 (parts[3], "latest-pre") == 0 || g_strcmp0 (parts[3], "latest-all") == 0;

      if (g_strcmp0 (parts[3], "latest") == 0)
        api = g_strdup_printf ("https://api.github.com/repos/%s/%s/releases/latest", parts[1], parts[2]);
      else if (pre)
        api = g_strdup_printf ("https://api.github.com/repos/%s/%s/releases?per_page=10", parts[1], parts[2]);
      else
        api = g_strdup_printf ("https://api.github.com/repos/%s/%s/releases/tags/%s", parts[1], parts[2], parts[3]);
      body = fetch (session, api, "application/vnd.github+json", 4 * 1024 * 1024, cancellable, error);
      if (body == NULL)
        return NULL;
      if (!json_parser_load_from_data (parser, g_bytes_get_data (body, NULL), g_bytes_get_size (body), error))
        return NULL;
      asset = release_asset (json_parser_get_root (parser), parts[4]);
      if (asset != NULL)
        return g_strdup (json_object_get_string_member (asset, "browser_download_url"));
      /* (no .zsync file: the AppImage it is for, named the same without it) */
      if (g_str_has_suffix (parts[4], ".zsync"))
        {
          g_autofree char *plain = g_strndup (parts[4], strlen (parts[4]) - strlen (".zsync"));
          const char      *digest = NULL;

          asset = release_asset (json_parser_get_root (parser), plain);
          if (asset != NULL)
            {
              g_autoptr (BzAppImageUpdate) update = g_new0 (BzAppImageUpdate, 1);

              update->url      = g_strdup (json_object_get_string_member (asset, "browser_download_url"));
              update->filename = g_strdup (json_object_get_string_member_with_default (asset, "name", ""));
              update->length   = json_object_get_int_member_with_default (asset, "size", 0);
              digest           = json_object_get_string_member_with_default (asset, "digest", NULL);
              if (digest != NULL && g_str_has_prefix (digest, "sha256:") && strlen (digest) == 7 + 64)
                update->sha256 = g_ascii_strdown (digest + 7, -1);
              if (g_str_has_prefix (update->url, "https://") && *update->filename != '\0' &&
                  strchr (update->filename, '/') == NULL && !g_str_has_prefix (update->filename, "."))
                {
                  *direct = g_steal_pointer (&update);
                  return NULL;
                }
            }
        }
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                   _ ("No file named like %s in the release"), parts[4]);
      return NULL;
    }

  g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
               _ ("This AppImage’s updates come from a kind of source Flamingo Store does not know: %s"), parts[0]);
  return NULL;
}

/* The file's checksum, remembered while its size and time stay the same */
static char *
file_checksum (const char    *path,
               GChecksumType  type,
               GCancellable  *cancellable)
{
  static GMutex      mutex;
  static GHashTable *cache = NULL;
  GStatBuf           st;
  g_autofree char   *key  = NULL;
  g_autoptr (GChecksum) sum = NULL;
  g_autoptr (GFile) file    = NULL;
  g_autoptr (GFileInputStream) in = NULL;
  guint8 buf[65536];
  char  *found = NULL;

  if (g_stat (path, &st) != 0)
    return NULL;
  key = g_strdup_printf ("%d|%s|%" G_GINT64_FORMAT "|%" G_GINT64_FORMAT, (int) type, path, (gint64) st.st_size, (gint64) st.st_mtime);
  g_mutex_lock (&mutex);
  if (cache == NULL)
    cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  found = g_strdup (g_hash_table_lookup (cache, key));
  g_mutex_unlock (&mutex);
  if (found != NULL)
    return found;

  file = g_file_new_for_path (path);
  in   = g_file_read (file, cancellable, NULL);
  if (in == NULL)
    return NULL;
  sum = g_checksum_new (type);
  for (;;)
    {
      gssize n = g_input_stream_read (G_INPUT_STREAM (in), buf, sizeof buf, cancellable, NULL);

      if (n < 0)
        return NULL;
      if (n == 0)
        break;
      g_checksum_update (sum, buf, n);
    }
  found = g_strdup (g_checksum_get_string (sum));
  g_mutex_lock (&mutex);
  if (g_hash_table_size (cache) > SHA1_CACHE_MAX)
    g_hash_table_remove_all (cache);
  g_hash_table_replace (cache, g_steal_pointer (&key), g_strdup (found));
  g_mutex_unlock (&mutex);
  return found;
}

/* Whether a newer build of the AppImage at @path is out: *@out set to it,
 * or NULL when the installed one is the newest. FALSE (with @error) when
 * it can't be told: no update information, no answer. */
gboolean
bz_appimage_check (SoupSession       *session,
                   const char        *path,
                   BzAppImageUpdate **out,
                   GCancellable      *cancellable,
                   GError           **error)
{
  g_autofree char *info            = NULL;
  g_autofree char *url             = NULL;
  g_autofree char *mine            = NULL;
  g_autoptr (GBytes) header        = NULL;
  g_autoptr (BzAppImageUpdate) newest = NULL;

  *out = NULL;
  info = bz_appimage_update_info (path);
  if (info == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   _ ("This AppImage does not say where its updates are"));
      return FALSE;
    }
  url = zsync_url (session, info, &newest, cancellable, error);
  if (url == NULL && newest == NULL)
    return FALSE;
  if (url != NULL)
    {
      header = fetch (session, url, NULL, ZSYNC_HEADER_MAX, cancellable, error);
      if (header == NULL)
        return FALSE;
      if (!bz_appimage_parse_zsync (g_bytes_get_data (header, NULL), g_bytes_get_size (header), url, &newest))
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, _ ("Could not read %s"), url);
          return FALSE;
        }
    }
  /* (newer: another checksum; told none, another file name) */
  if (newest->sha1 != NULL || newest->sha256 != NULL)
    {
      mine = file_checksum (path, newest->sha1 != NULL ? G_CHECKSUM_SHA1 : G_CHECKSUM_SHA256, cancellable);
      if (mine == NULL)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("Could not read %s"), path);
          return FALSE;
        }
      if (g_strcmp0 (mine, newest->sha1 != NULL ? newest->sha1 : newest->sha256) != 0)
        *out = g_steal_pointer (&newest);
    }
  else
    {
      g_autofree char *name = g_path_get_basename (path);

      if (newest->filename != NULL && g_strcmp0 (name, newest->filename) != 0)
        *out = g_steal_pointer (&newest);
    }
  return TRUE;
}

/* ------------------------------------------------------------------ */
/* the update */

/* Fetches @update beside the AppImage at @path, checks its SHA-1 and puts
 * it in place: under its own new name when it has one (the old file then
 * goes), else the old one's. Returns the path it is at now. */
char *
bz_appimage_apply (SoupSession            *session,
                   const char             *path,
                   const BzAppImageUpdate *update,
                   BzAppImageProgress      progress,
                   gpointer                user_data,
                   GCancellable           *cancellable,
                   GError                **error)
{
  g_autofree char *dir             = g_path_get_dirname (path);
  g_autofree char *part            = NULL;
  g_autofree char *target          = NULL;
  g_autoptr (SoupMessage) message  = NULL;
  g_autoptr (GInputStream) stream  = NULL;
  g_autoptr (GFile) part_file      = NULL;
  g_autoptr (GFileOutputStream) out = NULL;
  g_autoptr (GChecksum) sum        = g_checksum_new (update->sha1 != NULL ? G_CHECKSUM_SHA1 : G_CHECKSUM_SHA256);
  const char *want                 = update->sha1 != NULL ? update->sha1 : update->sha256;
  guint64 total                    = update->length;
  guint64 got                      = 0;
  guint8  buf[65536];
  gboolean ok                      = FALSE;

  /* (its new name, unless another file has it already) */
  target = update->filename != NULL ? g_build_filename (dir, update->filename, NULL) : NULL;
  if (target == NULL || (g_strcmp0 (target, path) != 0 && g_file_test (target, G_FILE_TEST_EXISTS)))
    g_set_str (&target, path);
  part   = g_strdup_printf ("%s/.%s.part", dir, update->filename != NULL ? update->filename : "appimage-update");
  part_file = g_file_new_for_path (part);

  message = soup_message_new (SOUP_METHOD_GET, update->url);
  if (message == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, _ ("Not an address: %s"), update->url);
      return NULL;
    }
  stream = soup_session_send (session, message, cancellable, error);
  if (stream == NULL)
    return NULL;
  if (!SOUP_STATUS_IS_SUCCESSFUL (soup_message_get_status (message)))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, _ ("%s answered %u"), update->url,
                   soup_message_get_status (message));
      return NULL;
    }
  if (total == 0)
    total = soup_message_headers_get_content_length (soup_message_get_response_headers (message));

  out = g_file_replace (part_file, NULL, FALSE, G_FILE_CREATE_PRIVATE, cancellable, error);
  if (out == NULL)
    return NULL;
  for (;;)
    {
      gssize n = g_input_stream_read (stream, buf, sizeof buf, cancellable, error);

      if (n < 0)
        goto out;
      if (n == 0)
        break;
      if (!g_output_stream_write_all (G_OUTPUT_STREAM (out), buf, n, NULL, cancellable, error))
        goto out;
      g_checksum_update (sum, buf, n);
      got += n;
      if (progress != NULL && total > 0)
        progress (MIN ((double) got / total, 1.0), user_data);
    }
  if (!g_output_stream_close (G_OUTPUT_STREAM (out), cancellable, error))
    goto out;
  if (want != NULL && g_strcmp0 (g_checksum_get_string (sum), want) != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                   _ ("The download of %s does not match what its release says it is"),
                   update->filename != NULL ? update->filename : update->url);
      goto out;
    }
  if (g_chmod (part, 0755) != 0 || g_rename (part, target) != 0)
    {
      int err = errno;

      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (err), _ ("Could not put %s in place: %s"),
                   target, g_strerror (err));
      goto out;
    }
  if (g_strcmp0 (target, path) != 0)
    g_unlink (path);
  ok = TRUE;

out:
  if (!ok)
    g_unlink (part);
  return ok ? g_steal_pointer (&target) : NULL;
}
