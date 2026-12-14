#pragma once

#include <limits>
#include <optional>

#include <qguiapplication.h>
#include <qpointer.h>
#include <qquickwindow.h>

namespace qs::windows {

// GUI thread only. Sample the same exposed window across pings so transient
// popups cannot keep a stalled shell alive. Never wait for the render thread.
class RenderProbe: public QObject {
public:
	std::optional<int> sample() {
		if (!eligible(this->target)) {
			QObject::disconnect(this->pending);
			this->target = nullptr;
			for (auto* window: QGuiApplication::topLevelWindows()) {
				auto* quick = qobject_cast<QQuickWindow*>(window);
				if (!eligible(quick)) continue;
				if (!this->target || area(quick) > area(this->target)) this->target = quick;
			}
			if (!this->target) return {};
			// A replacement starts a fresh observation window.
			this->increment();
		}
		if (!this->pending) {
			this->pending = QObject::connect(
			    this->target, &QQuickWindow::frameSwapped, this, [this] { this->increment(); },
			    Qt::ConnectionType(Qt::SingleShotConnection | Qt::QueuedConnection)
			);
		}
		// Force a swap even on a static desktop, and wake a starved update loop.
		this->target->update();
		return this->sequence;
	}

private:
	static bool eligible(QQuickWindow* window) {
		return window && window->isVisible() && window->isExposed() && !window->size().isEmpty()
		    && window->visibility() != QWindow::Minimized;
	}
	static qint64 area(QWindow* window) { return qint64(window->width()) * window->height(); }
	void increment() {
		this->sequence = this->sequence == std::numeric_limits<int>::max() ? 0 : this->sequence + 1;
	}

	QPointer<QQuickWindow> target;
	QMetaObject::Connection pending;
	int sequence = 0;
};

} // namespace qs::windows
