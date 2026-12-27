#include "App.h"

#include <string.h>

extern const AppImpl MAP_APP, SAVED_APP, COMPASS_APP, CONNECT_APP, SETTINGS_APP;

namespace {
const Apps::Entry ENTRIES[] = {
  { "Map", 0, &MAP_APP }, { "Saved", 0, &SAVED_APP }, { "Compass", 1, &COMPASS_APP }, { "Connect", 1, &CONNECT_APP }, { "Settings", 1, &SETTINGS_APP },
};
static_assert(sizeof(ENTRIES) / sizeof(ENTRIES[0]) == Apps::COUNT, "COUNT apps");
}

const Apps::Entry &Apps::entry(int i) { return ENTRIES[i < 0 || i >= COUNT ? 0 : i]; }

int Apps::indexOf(const char *name) {
  for (int i = 0; i < COUNT; i++)
    if (!strcasecmp(ENTRIES[i].name, name)) return i;
  return -1;
}

void Apps::setText(lv_obj_t *label, const char *text) {
  if (label && strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}
