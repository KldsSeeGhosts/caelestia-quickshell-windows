#pragma once

#include <algorithm>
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
	QString unsampledReason() const {
		switch (this->reason) {
		case Eligible: return {};
		case NoWindows: return QStringLiteral("no-windows");
		case Hidden: return QStringLiteral("hidden");
		case Minimized: return QStringLiteral("minimized");
		case ZeroSize: return QStringLiteral("zero-size");
		case NotExposed: return QStringLiteral("not-exposed");
		}
		Q_UNREACHABLE();
	}

	std::optional<int> sample() {
		if (classify(this->target) != Eligible) {
			QObject::disconnect(this->pending);
			this->target = nullptr;
			this->reason = NoWindows;
			for (auto* window: QGuiApplication::topLevelWindows()) {
				auto* quick = qobject_cast<QQuickWindow*>(window);
				const auto state = classify(quick);
				this->reason = std::max(this->reason, state);
				if (state != Eligible) continue;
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
	// Report the closest candidate, independent of top-level window order.
	enum State { NoWindows, Hidden, Minimized, ZeroSize, NotExposed, Eligible };
	State reason = NoWindows;
	static State classify(QQuickWindow* window) {
		if (!window) return NoWindows;
		if (!window->isVisible()) return Hidden;
		if (window->visibility() == QWindow::Minimized) return Minimized;
		if (window->size().isEmpty()) return ZeroSize;
		return window->isExposed() ? Eligible : NotExposed;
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
