// What the SDK's overlay sources need from the parts of the SDK this program leaves out.
#include <rex/logging/api.h>
#include <rex/ui/immediate_drawer.h>

namespace rex {
spdlog::logger* GetLoggerRaw(LogCategoryId) {
  return nullptr;
}
LogCategoryId RegisterLogCategory(const char*) {
  return LogCategoryId(0);
}

namespace ui {
void ImmediateDrawer::Begin(UIDrawContext&, float, float) {}
void ImmediateDrawer::End() {}
}  // namespace ui
}  // namespace rex
