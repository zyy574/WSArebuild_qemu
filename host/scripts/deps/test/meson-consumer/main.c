#include <glib.h>
#include <glib-object.h>
#include <pixman.h>
#include <zlib.h>
#include <stdio.h>
int main(void){
  gchar *s = g_strconcat("t2", "-meson", NULL);
  pixman_image_t *i = pixman_image_create_bits(PIXMAN_a8r8g8b8, 2, 2, NULL, 0);
  printf("%s %s %s\n", s, pixman_version_string(), zlibVersion());
  pixman_image_unref(i);
  g_free(s);
  return 0;
}
