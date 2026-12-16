/* T2 sysroot 冒烟测试：一次链接 glib/gobject/gio、pixman、zlib、libxml2、lz4、libpng，
   并真实调用（验证 MSVC ABI 静态链接 + 运行时可用）。 */
#include <stdio.h>
#include <string.h>

#include <zlib.h>
#include <pixman.h>
#include <lz4.h>
#include <png.h>
#include <libxml/parser.h>
#include <glib.h>
#include <glib-object.h>
#include <gio/gio.h>

int main (void)
{
  int fails = 0;

  /* zlib */
  if (strcmp (zlibVersion (), ZLIB_VERSION) != 0) { printf ("zlib BAD\n"); fails++; }

  /* pixman */
  pixman_image_t *img = pixman_image_create_bits (PIXMAN_a8r8g8b8, 8, 8, NULL, 0);
  if (!img) { printf ("pixman BAD\n"); fails++; } else pixman_image_unref (img);

  /* lz4 */
  char buf[64]; int n = LZ4_compress_default ("hello-hello", buf, 11, sizeof buf);
  if (n <= 0) { printf ("lz4 BAD\n"); fails++; }

  /* libpng (只取版本号, 不真解图) */
  if (png_access_version_number () == 0) { printf ("png BAD\n"); fails++; }

  /* libxml2 */
  const char *xmltext = "<root a='1'><c/></root>";
  xmlDocPtr doc = xmlReadMemory (xmltext, (int) strlen (xmltext), NULL, NULL, 0);
  if (!doc) { printf ("libxml2 BAD\n"); fails++; }
  else {
    xmlNodePtr root = xmlDocGetRootElement (doc);
    if (!root || strcmp ((const char *) root->name, "root") != 0) { printf ("libxml2 root BAD\n"); fails++; }
    xmlFreeDoc (doc);
  }

  /* glib */
  gchar *s = g_strdup_printf ("%s-%d", "glib", GLIB_MAJOR_VERSION);
  if (strcmp (s, "glib-2") != 0) { printf ("glib BAD (%s)\n", s); fails++; }
  g_free (s);

  /* gobject：注册类型 + 反射式实例化 */
  GObject *o = g_object_new (G_TYPE_OBJECT, NULL);
  if (!o || !G_IS_OBJECT (o)) { printf ("gobject BAD\n"); fails++; }
  else {
    gchar *tn = g_strdup (G_OBJECT_TYPE_NAME (o));
    printf ("gobject type=%s\n", tn);
    g_free (tn);
    g_object_unref (o);
  }

  /* gio：GFile 解析路径（不需要真实文件） */
  GFile *f = g_file_new_for_path ("C:\\Windows");
  gchar *base = g_file_get_basename (f);
  if (!base || strlen (base) == 0) { printf ("gio BAD\n"); fails++; }
  g_free (base);
  g_object_unref (f);

  printf ("pixman=%s png=%lu lz4=%d glib=%d.%d.%d\n",
          pixman_version_string (), (unsigned long) png_access_version_number (),
          LZ4_versionNumber (), GLIB_MAJOR_VERSION, GLIB_MINOR_VERSION, GLIB_MICRO_VERSION);

  xmlCleanupParser ();
  if (fails == 0) { printf ("SMOKE OK\n"); return 0; }
  printf ("SMOKE FAILED (%d)\n", fails);
  return 1;
}

