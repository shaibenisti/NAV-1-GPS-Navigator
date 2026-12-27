// The storage part of the Settings app: what fills the card, files on it, one file.
#pragma once

#include <lvgl.h>

namespace StoragePages {
  void showStorage();                    // the next build() shows this page
  void showFiles();                      // (in the folder shown last)
  void build(lv_obj_t *content);
  void update();
  void close();                          // forget the LVGL objects
  bool back();                           // the back button: true = went to another of these pages, false = leave
}
