#pragma once

#include <qtypes.h>

#include "move_size_operation.hpp"

namespace qs::windows {

// Bits packed into WM_SD_STARTED's lParam by the Super-drag worker.
constexpr quint32 SUPER_DRAG_FLAG_RESIZE = 1;
constexpr quint32 SUPER_DRAG_FLAG_LEFT = 2;
constexpr quint32 SUPER_DRAG_FLAG_TOP = 4;

[[nodiscard]] constexpr MoveSizeOperation moveSizeOperationForSuperDragFlags(quint32 flags) {
	return (flags & SUPER_DRAG_FLAG_RESIZE) != 0 ? MoveSizeOperation::Resize : MoveSizeOperation::Move;
}

} // namespace qs::windows
