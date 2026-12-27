/* bz-snap.c
 *
 * Snaps, when the user turns Snap Support on (Preferences): the Snap
 * Store's search (its public API, as snapd's own `snap find` asks it), and
 * snapd's own REST API on its socket for what is installed, what has an
 * update, and installing, updating and removing (snapd asks polkit for the
 * user's password itself, as with `snap install`). Nothing here is used
 * while Snap Support is off, or without snapd.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "FLAMINGO::SNAP"

#include "config.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gi18n.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <string.h>
#include <sys/utsname.h>

#include "bz-snap.h"

#define STORE_FIELDS "title,summary,description,version,media,publisher,license,website,store-url," \
                     "confinement,common-ids,download,type"
#define FIND_MAX 30

void
bz_snap_free (BzSnap *snap)
{
  if (snap == NULL)
    return;
  g_free (snap->name);
  g_free (snap->title);
  g_free (snap->summary);
  g_free (snap->description);
  g_free (snap->version);
  g_free (snap->publisher);
  g_free (snap->license);
  g_free (snap->website);
  g_free (snap->store_url);
  g_free (snap->confinement);
  g_free (snap->common_id);
  g_free (snap->icon);
  g_clear_pointer (&snap->screenshots, g_ptr_array_unref);
  g_free (snap);
}

/* (a test's stand-ins: a socket of its own, a store of its own) */
static const char *
socket_path (void)
{
  const char *path = g_getenv ("FLAMINGO_SNAPD_SOCKET");

  return path != NULL && *path != '\0' ? path : "/run/snapd.socket";
}

static const char *
store_base (void)
{
  const char *base = g_getenv ("FLAMINGO_SNAP_STORE");

  return base != NULL && *base != '\0' ? base : "https://api.snapcraft.io";
}

/* snapd is installed and running (its socket is there) */
gboolean
bz_snapd_present (void)
{
  return g_file_test (socket_path (), G_FILE_TEST_EXISTS);
}

/* Snap Support is on, and there is snapd to install snaps with */
gboolean
bz_snap_wanted (void)
{
  GSettingsSchemaSource *source      = g_settings_schema_source_get_default ();
  g_autoptr (GSettingsSchema) schema = NULL;
  g_autoptr (GSettings) settings     = NULL;

  schema = source != NULL ? g_settings_schema_source_lookup (source, APPLICATION_ID, TRUE) : NULL;
  if (schema == NULL || !g_settings_schema_has_key (schema, "snap-support"))
    return FALSE;
  settings = g_settings_new (APPLICATION_ID);
  return g_settings_get_boolean (settings, "snap-support") && bz_snapd_present ();
}

/* ------------------------------------------------------------------ */
/* JSON */

static const char *
str_of (JsonObject *obj,
        const char *name)
{
  JsonNode *node = obj != NULL ? json_object_get_member (obj, name) : NULL;

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) || json_node_get_value_type (node) != G_TYPE_STRING)
    return NULL;
  return json_node_get_string (node);
}

static char *
dup_nonempty (const char *s)
{
  return s != NULL && *s != '\0' ? g_strdup (s) : NULL;
}

static JsonObject *
obj_of (JsonObject *obj,
        const char *name)
{
  JsonNode *node = obj != NULL ? json_object_get_member (obj, name) : NULL;

  return node != NULL && JSON_NODE_HOLDS_OBJECT (node) ? json_node_get_object (node) : NULL;
}

static JsonArray *
array_of (JsonObject *obj,
          const char *name)
{
  JsonNode *node = obj != NULL ? json_object_get_member (obj, name) : NULL;

  return node != NULL && JSON_NODE_HOLDS_ARRAY (node) ? json_node_get_array (node) : NULL;
}

static gint64
int_of (JsonObject *obj,
        const char *name)
{
  JsonNode *node = obj != NULL ? json_object_get_member (obj, name) : NULL;

  return node != NULL && JSON_NODE_HOLDS_VALUE (node) ? json_node_get_int (node) : 0;
}

static gboolean
bool_of (JsonObject *obj,
         const char *name)
{
  JsonNode *node = obj != NULL ? json_object_get_member (obj, name) : NULL;

  return node != NULL && JSON_NODE_HOLDS_VALUE (node) && json_node_get_boolean (node);
}

/* The publisher (its name) and the media (its icon, its screenshots) of a
 * snap's description, as snapd and the store both give them */
static void
read_common (BzSnap     *snap,
             JsonObject *obj)
{
  JsonObject *publisher = obj_of (obj, "publisher");
  JsonArray  *media     = array_of (obj, "media");
  JsonArray  *ids       = array_of (obj, "common-ids");

  snap->title       = dup_nonempty (str_of (obj, "title"));
  snap->summary     = dup_nonempty (str_of (obj, "summary"));
  snap->description = dup_nonempty (str_of (obj, "description"));
  snap->license     = dup_nonempty (str_of (obj, "license"));
  snap->website     = dup_nonempty (str_of (obj, "website"));
  snap->store_url   = dup_nonempty (str_of (obj, "store-url"));
  if (publisher != NULL)
    {
      const char *validation = str_of (publisher, "validation");

      snap->publisher = dup_nonempty (str_of (publisher, "display-name"));
      if (snap->publisher == NULL)
        snap->publisher = dup_nonempty (str_of (publisher, "username"));
      snap->verified = g_strcmp0 (validation, "verified") == 0 || g_strcmp0 (validation, "starred") == 0;
    }
  if (ids != NULL && json_array_get_length (ids) > 0)
    {
      JsonNode *first = json_array_get_element (ids, 0);

      if (JSON_NODE_HOLDS_VALUE (first) && json_node_get_value_type (first) == G_TYPE_STRING)
        snap->common_id = dup_nonempty (json_node_get_string (first));
    }
  snap->screenshots = g_ptr_array_new_with_free_func (g_free);
  for (guint i = 0; media != NULL && i < json_array_get_length (media); i++)
    {
      JsonObject *m    = json_array_get_object_element (media, i);
      const char *type = str_of (m, "type");
      const char *url  = str_of (m, "url");
      gint64      w    = int_of (m, "width");
      gint64      h    = int_of (m, "height");

      if (url == NULL || !g_str_has_prefix (url, "https://"))
        continue;
      if (g_strcmp0 (type, "icon") == 0 && snap->icon == NULL)
        snap->icon = g_strdup (url);
      /* (not the small pictures some put among them: a banner's icon) */
      else if (g_strcmp0 (type, "screenshot") == 0 && (w == 0 || w >= 400) && (h == 0 || h >= 250))
        g_ptr_array_add (snap->screenshots, g_strdup (url));
    }
}

/* ------------------------------------------------------------------ */
/* snapd's API, on its socket */

/* HTTP/1.1's chunks, joined (snapd answers HTTP/1.0 without them, but
 * just in case) */
static GBytes *
dechunk (const char *body,
         gsize       len)
{
  GByteArray *out = g_byte_array_new ();
  const char *p   = body;
  const char *end = body + len;

  while (p < end)
    {
      char   *after = NULL;
      gsize   size  = g_ascii_strtoull (p, &after, 16);
      const char *nl = memchr (p, '\n', end - p);

      if (nl == NULL || size == 0)
        break;
      p = nl + 1;
      if ((gsize) (end - p) < size)
        size = end - p;
      g_byte_array_append (out, (const guint8 *) p, size);
      p += size;
      if (p < end && *p == '\r')
        p++;
      if (p < end && *p == '\n')
        p++;
    }
  return g_byte_array_free_to_bytes (out);
}

/* One request to snapd: its answer's object ({"type", "result",
 * "change"…}); an error with snapd's message when it is one. Blocks:
 * fibers only. */
static JsonObject *
snapd_request (const char   *method,
               const char   *path,
               const char   *body,
               GCancellable *cancellable,
               GError      **error)
{
  g_autoptr (GSocketClient) client     = g_socket_client_new ();
  g_autoptr (GSocketAddress) address   = g_unix_socket_address_new (socket_path ());
  g_autoptr (GSocketConnection) conn   = NULL;
  g_autoptr (GString) request          = g_string_new (NULL);
  g_autoptr (GByteArray) answer        = g_byte_array_new ();
  g_autoptr (GBytes) payload           = NULL;
  g_autoptr (JsonParser) parser        = NULL;
  const char *text                     = NULL;
  const char *split                    = NULL;
  JsonNode   *root                     = NULL;
  JsonObject *obj                      = NULL;
  guint8      buffer[16384];

  conn = g_socket_client_connect (client, G_SOCKET_CONNECTABLE (address), cancellable, error);
  if (conn == NULL)
    {
      g_prefix_error (error, "snapd: ");
      return NULL;
    }
  g_string_append_printf (request,
                          "%s %s HTTP/1.0\r\n"
                          "Host: localhost\r\n"
                          "User-Agent: Flamingo-Store\r\n"
                          /* (snapd asks polkit for the password itself) */
                          "X-Allow-Interaction: true\r\n",
                          method, path);
  if (body != NULL)
    g_string_append_printf (request, "Content-Type: application/json\r\nContent-Length: %zu\r\n", strlen (body));
  g_string_append (request, "\r\n");
  if (body != NULL)
    g_string_append (request, body);
  if (!g_output_stream_write_all (g_io_stream_get_output_stream (G_IO_STREAM (conn)),
                                  request->str, request->len, NULL, cancellable, error))
    return NULL;

  for (;;)
    {
      gssize n = g_input_stream_read (g_io_stream_get_input_stream (G_IO_STREAM (conn)),
                                      buffer, sizeof buffer, cancellable, error);

      if (n < 0)
        return NULL;
      if (n == 0)
        break;
      g_byte_array_append (answer, buffer, n);
    }
  g_byte_array_append (answer, (const guint8 *) "", 1);

  text  = (const char *) answer->data;
  split = strstr (text, "\r\n\r\n");
  if (!g_str_has_prefix (text, "HTTP/") || split == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "snapd: %s", _ ("an answer it could not read"));
      return NULL;
    }
  {
    g_autofree char *head = g_ascii_strdown (text, split - text);
    const char      *data = split + 4;
    gsize            len  = answer->len - 1 - (data - text);

    payload = strstr (head, "transfer-encoding: chunked") != NULL ? dechunk (data, len) : g_bytes_new (data, len);
  }

  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, g_bytes_get_data (payload, NULL), g_bytes_get_size (payload), error))
    {
      g_prefix_error (error, "snapd: ");
      return NULL;
    }
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "snapd: %s", _ ("an answer it could not read"));
      return NULL;
    }
  obj = json_node_get_object (root);
  if (g_strcmp0 (str_of (obj, "type"), "error") == 0)
    {
      JsonObject *result  = obj_of (obj, "result");
      const char *message = str_of (result, "message");
      const char *kind    = str_of (result, "kind");

      /* (the password asked for and not given) */
      if (int_of (obj, "status-code") == 403 || g_strcmp0 (kind, "auth-cancelled") == 0)
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "%s",
                     message != NULL ? message : _ ("Not allowed"));
      else
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
                     message != NULL ? message : _ ("snapd could not do it"));
      return NULL;
    }
  return json_object_ref (obj);
}

/* The menu entry snapd made for an installed snap's app: its own name's
 * first (vlc_vlc.desktop), else the first of its apps' */
char *
bz_snap_desktop_file (const char *name)
{
  const char      *dir    = "/var/lib/snapd/desktop/applications";
  g_autofree char *own    = g_strdup_printf ("%s/%s_%s.desktop", dir, name, name);
  g_autofree char *prefix = g_strdup_printf ("%s_", name);
  g_autoptr (GDir) handle = NULL;
  const char *file        = NULL;
  char       *first       = NULL;

  if (g_file_test (own, G_FILE_TEST_IS_REGULAR))
    return g_steal_pointer (&own);
  handle = g_dir_open (dir, 0, NULL);
  while (handle != NULL && (file = g_dir_read_name (handle)) != NULL)
    {
      g_autofree char *path = NULL;

      if (!g_str_has_prefix (file, prefix) || !g_str_has_suffix (file, ".desktop"))
        continue;
      path = g_build_filename (dir, file, NULL);
      if (first == NULL || g_strcmp0 (path, first) < 0)
        {
          g_free (first);
          first = g_steal_pointer (&path);
        }
    }
  return first;
}

/* The icon a menu entry names, when it is a file (snapd's are) */
static char *
desktop_icon (const char *desktop)
{
  g_autoptr (GKeyFile) keys = g_key_file_new ();
  g_autofree char *icon     = NULL;

  if (desktop == NULL || !g_key_file_load_from_file (keys, desktop, G_KEY_FILE_NONE, NULL))
    return NULL;
  icon = g_key_file_get_string (keys, G_KEY_FILE_DESKTOP_GROUP, G_KEY_FILE_DESKTOP_KEY_ICON, NULL);
  if (icon == NULL || !g_path_is_absolute (icon) || !g_file_test (icon, G_FILE_TEST_IS_REGULAR))
    return NULL;
  return g_steal_pointer (&icon);
}

/* The installed snaps that are programs (not bases, snapd itself, kernels
 * or themes), as BzSnaps. Blocks: fibers only. */
GPtrArray *
bz_snap_list_installed (GCancellable *cancellable,
                        GError      **error)
{
  g_autoptr (JsonObject) answer = snapd_request ("GET", "/v2/snaps", NULL, cancellable, error);
  g_autoptr (GPtrArray) snaps   = NULL;
  JsonArray *result             = NULL;

  if (answer == NULL)
    return NULL;
  result = array_of (answer, "result");
  snaps  = g_ptr_array_new_with_free_func ((GDestroyNotify) bz_snap_free);
  for (guint i = 0; result != NULL && i < json_array_get_length (result); i++)
    {
      JsonObject *obj               = json_array_get_object_element (result, i);
      JsonArray  *apps              = array_of (obj, "apps");
      g_autoptr (BzSnap) snap       = NULL;
      g_autofree char *desktop      = NULL;

      if (obj == NULL || str_of (obj, "name") == NULL || g_strcmp0 (str_of (obj, "type"), "app") != 0)
        continue;
      /* (a snap of no program: content for others, such as themes) */
      if (apps == NULL || json_array_get_length (apps) == 0)
        continue;
      snap              = g_new0 (BzSnap, 1);
      snap->name        = g_strdup (str_of (obj, "name"));
      snap->version     = dup_nonempty (str_of (obj, "version"));
      snap->confinement = dup_nonempty (str_of (obj, "confinement"));
      snap->size        = int_of (obj, "installed-size");
      read_common (snap, obj);
      for (guint j = 0; j < json_array_get_length (apps); j++)
        if (str_of (json_array_get_object_element (apps, j), "desktop-file") != NULL)
          snap->gui = TRUE;
      /* (its own icon, on this computer, before the store's) */
      desktop = bz_snap_desktop_file (snap->name);
      {
        g_autofree char *icon = desktop_icon (desktop);

        if (icon != NULL)
          {
            g_free (snap->icon);
            snap->icon = g_steal_pointer (&icon);
          }
      }
      g_ptr_array_add (snaps, g_steal_pointer (&snap));
    }
  return g_steal_pointer (&snaps);
}

/* The installed snaps with a newer version out: name to that version.
 * Blocks: fibers only. */
GHashTable *
bz_snap_list_refreshable (GCancellable *cancellable,
                          GError      **error)
{
  g_autoptr (GError) local_error = NULL;
  g_autoptr (JsonObject) answer  = NULL;
  GHashTable *out                = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  JsonArray  *result             = NULL;

  answer = snapd_request ("GET", "/v2/find?select=refresh", NULL, cancellable, &local_error);
  /* (snapd says "no snaps to refresh" as an error) */
  if (answer == NULL)
    {
      g_debug ("refreshable snaps: %s", local_error->message);
      return out;
    }
  result = array_of (answer, "result");
  for (guint i = 0; result != NULL && i < json_array_get_length (result); i++)
    {
      JsonObject *obj = json_array_get_object_element (result, i);

      if (str_of (obj, "name") != NULL)
        g_hash_table_replace (out, g_strdup (str_of (obj, "name")), g_strdup (str_of (obj, "version")));
    }
  return out;
}

/* The version of an installed snap; NULL when it is not installed */
char *
bz_snap_installed_version (const char *name)
{
  g_autofree char *escaped      = g_uri_escape_string (name, NULL, FALSE);
  g_autofree char *path         = g_strdup_printf ("/v2/snaps/%s", escaped);
  g_autoptr (JsonObject) answer = snapd_request ("GET", path, NULL, NULL, NULL);

  return answer != NULL ? dup_nonempty (str_of (obj_of (answer, "result"), "version")) : NULL;
}

/* How far a change of snapd's has got: its tasks' progress, together */
static double
change_fraction (JsonObject  *change,
                 const char **status)
{
  JsonArray *tasks = array_of (change, "tasks");
  double     sum   = 0.0;
  guint      n     = 0;

  for (guint i = 0; tasks != NULL && i < json_array_get_length (tasks); i++)
    {
      JsonObject *task     = json_array_get_object_element (tasks, i);
      JsonObject *progress = obj_of (task, "progress");
      gint64      done     = int_of (progress, "done");
      gint64      total    = int_of (progress, "total");
      const char *state    = str_of (task, "status");

      n++;
      if (g_strcmp0 (state, "Done") == 0 || g_strcmp0 (state, "Undone") == 0 || g_strcmp0 (state, "Hold") == 0)
        sum += 1.0;
      else if (total > 0)
        sum += CLAMP ((double) done / (double) total, 0.0, 1.0);
      if (g_strcmp0 (state, "Doing") == 0 && status != NULL)
        *status = str_of (task, "summary");
    }
  return n > 0 ? sum / n : 0.0;
}

/* Installs, updates or removes a snap (@action: "install", "refresh",
 * "remove"), telling @progress how far snapd has got; a classic snap
 * installed as one. Blocks until snapd is done: fibers only. */
gboolean
bz_snap_change (const char    *name,
                const char    *action,
                BzSnapProgress progress,
                gpointer       user_data,
                GCancellable  *cancellable,
                GError       **error)
{
  g_autofree char *escaped      = g_uri_escape_string (name, NULL, FALSE);
  g_autofree char *path         = g_strdup_printf ("/v2/snaps/%s", escaped);
  g_autoptr (JsonBuilder) build = json_builder_new ();
  g_autoptr (JsonGenerator) gen = json_generator_new ();
  g_autoptr (JsonNode) body     = NULL;
  g_autofree char *text         = NULL;
  g_autoptr (JsonObject) answer = NULL;
  g_autofree char *change_path  = NULL;
  gboolean classic              = FALSE;
  gboolean aborted              = FALSE;

  /* (a classic snap is installed only when asked as one: its confinement,
   * as the store says) */
  if (g_strcmp0 (action, "install") == 0)
    {
      g_autofree char *find          = g_strdup_printf ("/v2/find?name=%s", escaped);
      g_autoptr (JsonObject) found   = snapd_request ("GET", find, NULL, cancellable, NULL);
      JsonArray *result              = found != NULL ? array_of (found, "result") : NULL;

      if (result != NULL && json_array_get_length (result) > 0)
        classic = g_strcmp0 (str_of (json_array_get_object_element (result, 0), "confinement"), "classic") == 0;
    }

  json_builder_begin_object (build);
  json_builder_set_member_name (build, "action");
  json_builder_add_string_value (build, action);
  if (classic)
    {
      json_builder_set_member_name (build, "classic");
      json_builder_add_boolean_value (build, TRUE);
    }
  json_builder_end_object (build);
  body = json_builder_get_root (build);
  json_generator_set_root (gen, body);
  text = json_generator_to_data (gen, NULL);

  answer = snapd_request ("POST", path, text, cancellable, error);
  if (answer == NULL)
    return FALSE;
  if (str_of (answer, "change") == NULL)
    return TRUE;
  change_path = g_strdup_printf ("/v2/changes/%s", str_of (answer, "change"));

  for (;;)
    {
      g_autoptr (GError) poll_error = NULL;
      g_autoptr (JsonObject) state  = snapd_request ("GET", change_path, NULL, NULL, &poll_error);
      JsonObject *change            = state != NULL ? obj_of (state, "result") : NULL;
      const char *status            = NULL;
      double      fraction          = 0.0;

      if (change == NULL)
        {
          g_propagate_error (error, g_steal_pointer (&poll_error));
          return FALSE;
        }
      fraction = change_fraction (change, &status);
      if (progress != NULL)
        progress (fraction, status, user_data);
      if (bool_of (change, "ready"))
        {
          if (aborted)
            {
              g_set_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "%s", _ ("Cancelled"));
              return FALSE;
            }
          if (g_strcmp0 (str_of (change, "status"), "Done") != 0)
            {
              const char *err = str_of (change, "err");

              g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s",
                           err != NULL ? err : _ ("snapd could not do it"));
              return FALSE;
            }
          return TRUE;
        }
      /* (cancelled: snapd undoes what it did) */
      if (!aborted && cancellable != NULL && g_cancellable_is_cancelled (cancellable))
        {
          g_autoptr (JsonObject) abort = snapd_request ("POST", change_path, "{\"action\":\"abort\"}", NULL, NULL);

          aborted = TRUE;
        }
      g_usleep (300 * 1000);
    }
}

/* ------------------------------------------------------------------ */
/* the Snap Store's search */

/* The Snap Store's name for this computer's architecture */
static const char *
store_architecture (void)
{
  struct utsname u;

  if (uname (&u) != 0)
    return "amd64";
  if (g_strcmp0 (u.machine, "x86_64") == 0)
    return "amd64";
  if (g_strcmp0 (u.machine, "aarch64") == 0)
    return "arm64";
  if (g_str_has_prefix (u.machine, "armv7") || g_str_has_prefix (u.machine, "armv8l"))
    return "armhf";
  if (g_strcmp0 (u.machine, "i686") == 0 || g_strcmp0 (u.machine, "i386") == 0)
    return "i386";
  return u.machine[0] != '\0' ? "unknown" : "amd64";
}

/* The programs the Snap Store finds for @terms (the store's best first,
 * at most 30), as BzSnaps. Blocks: fibers only. */
GPtrArray *
bz_snap_store_find (const char *const *terms,
                    GCancellable      *cancellable,
                    GError           **error)
{
  g_autofree char *query          = g_strjoinv (" ", (char **) terms);
  g_autofree char *escaped        = g_uri_escape_string (query, NULL, FALSE);
  g_autofree char *uri            = NULL;
  g_autoptr (SoupSession) session = soup_session_new ();
  g_autoptr (SoupMessage) message = NULL;
  g_autoptr (GBytes) bytes        = NULL;
  g_autoptr (JsonParser) parser   = json_parser_new ();
  g_autoptr (GPtrArray) snaps     = NULL;
  JsonNode  *root                 = NULL;
  JsonArray *results              = NULL;
  const char *arch                = store_architecture ();

  if (g_strcmp0 (arch, "unknown") == 0)
    return g_ptr_array_new_with_free_func ((GDestroyNotify) bz_snap_free);

  uri     = g_strdup_printf ("%s/v2/snaps/find?q=%s&fields=" STORE_FIELDS, store_base (), escaped);
  message = soup_message_new (SOUP_METHOD_GET, uri);
  if (message == NULL)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "%s", uri);
      return NULL;
    }
  soup_session_set_user_agent (session, "Flamingo-Store");
  soup_message_headers_append (soup_message_get_request_headers (message), "Snap-Device-Series", "16");
  soup_message_headers_append (soup_message_get_request_headers (message), "Snap-Device-Architecture", arch);
  bytes = soup_session_send_and_read (session, message, cancellable, error);
  if (bytes == NULL)
    return NULL;
  if (soup_message_get_status (message) != SOUP_STATUS_OK)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Snap Store: %u %s",
                   soup_message_get_status (message), soup_message_get_reason_phrase (message));
      return NULL;
    }
  if (!json_parser_load_from_data (parser, g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes), error))
    return NULL;
  root = json_parser_get_root (parser);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root))
    return g_ptr_array_new_with_free_func ((GDestroyNotify) bz_snap_free);
  results = array_of (json_node_get_object (root), "results");

  snaps = g_ptr_array_new_with_free_func ((GDestroyNotify) bz_snap_free);
  for (guint i = 0; results != NULL && i < json_array_get_length (results) && snaps->len < FIND_MAX; i++)
    {
      JsonObject *result      = json_array_get_object_element (results, i);
      JsonObject *revision    = obj_of (result, "revision");
      JsonObject *about       = obj_of (result, "snap");
      JsonObject *download    = obj_of (revision, "download");
      g_autoptr (BzSnap) snap = NULL;

      if (str_of (result, "name") == NULL || about == NULL)
        continue;
      /* (programs only: not bases, kernels, snapd itself) */
      if (str_of (revision, "type") != NULL && g_strcmp0 (str_of (revision, "type"), "app") != 0)
        continue;
      snap              = g_new0 (BzSnap, 1);
      snap->name        = g_strdup (str_of (result, "name"));
      snap->version     = dup_nonempty (str_of (revision, "version"));
      snap->confinement = dup_nonempty (str_of (revision, "confinement"));
      snap->size        = int_of (download, "size");
      read_common (snap, about);
      /* (the store gives common-ids with the revision) */
      if (snap->common_id == NULL)
        {
          JsonArray *ids = array_of (revision, "common-ids");

          if (ids != NULL && json_array_get_length (ids) > 0)
            snap->common_id = dup_nonempty (json_array_get_string_element (ids, 0));
        }
      g_ptr_array_add (snaps, g_steal_pointer (&snap));
    }
  return g_steal_pointer (&snaps);
}

/* A snap's description (plain text, its lists as "* ", "- ") as AppStream's
 * markup, as the app page shows descriptions */
char *
bz_snap_description_markup (const char *text)
{
  g_autoptr (GString) out = g_string_new (NULL);
  g_auto (GStrv) paras    = NULL;

  if (text == NULL || *text == '\0')
    return NULL;
  paras = g_regex_split_simple ("\\n\\s*\\n", text, 0, 0);
  for (guint i = 0; paras[i] != NULL; i++)
    {
      g_auto (GStrv) lines = g_strsplit (g_strstrip (paras[i]), "\n", -1);
      gboolean in_list     = FALSE;
      g_autoptr (GString) p = g_string_new (NULL);

      if (*paras[i] == '\0')
        continue;
      for (guint j = 0; lines[j] != NULL; j++)
        {
          char *line = g_strstrip (lines[j]);

          if (g_str_has_prefix (line, "* ") || g_str_has_prefix (line, "- ") || g_str_has_prefix (line, "• "))
            {
              g_autofree char *item = g_markup_escape_text (g_utf8_next_char (line) + 1, -1);

              if (p->len > 0)
                {
                  g_string_append_printf (out, "<p>%s</p>", p->str);
                  g_string_truncate (p, 0);
                }
              if (!in_list)
                g_string_append (out, "<ul>");
              in_list = TRUE;
              g_string_append_printf (out, "<li>%s</li>", g_strstrip (item));
              continue;
            }
          if (in_list)
            {
              g_string_append (out, "</ul>");
              in_list = FALSE;
            }
          if (*line == '\0')
            continue;
          {
            g_autofree char *escaped = g_markup_escape_text (line, -1);

            if (p->len > 0)
              g_string_append_c (p, ' ');
            g_string_append (p, escaped);
          }
        }
      if (in_list)
        g_string_append (out, "</ul>");
      if (p->len > 0)
        g_string_append_printf (out, "<p>%s</p>", p->str);
    }
  return out->len > 0 ? g_string_free (g_steal_pointer (&out), FALSE) : NULL;
}

/* End of bz-snap.c */
