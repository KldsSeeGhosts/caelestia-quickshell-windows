#pragma once

#include <qtypes.h>

namespace qs::windows {

// Inferred is a native move-size loop; Move and Resize are the operation a
// controller such as Super-drag already knows it started.
enum class MoveSizeOperation : quint8 { Inferred, Move, Resize };

} // namespace qs::windows
