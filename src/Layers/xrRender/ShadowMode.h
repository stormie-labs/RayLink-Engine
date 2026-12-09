#pragma once

namespace R_dsgraph
{
// Sun queues are disposable. Local lights retain theirs across frames.
enum class ShadowMode { None, Sun, Local };
}
