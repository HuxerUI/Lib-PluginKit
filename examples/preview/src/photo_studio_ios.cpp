#include "photo_studio.h"

#include <huxerui/app.h>

namespace {

const huxerui::Application application(photo_studio::StudioRoot, {.show_debug_overlay = false});

} // namespace
