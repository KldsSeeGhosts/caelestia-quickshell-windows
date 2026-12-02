#include "screencopy_view.hpp"

#include <memory>

#include <qt_windows.h>

#include <d3d11.h>

#include <qlogging.h>
#include <qloggingcategory.h>
#include <qmetaobject.h>
#include <qnamespace.h>
#include <qobject.h>
#include <qqmlinfo.h>
#include <qrunnable.h>
#include <qquickitem.h>
#include <qquickwindow.h>
#include <qsgrendererinterface.h>
#include <qsgsimpletexturenode.h>
#include <qsgtexture.h>
#include <qsgtexture_platform.h>
#include <qsize.h>
#include <qtimer.h>
#include <qtmetamacros.h>

#include "../../core/qmlscreen.hpp"
#include "../capture.hpp"
#include "../capture_texture.hpp"
#include "../util.hpp"
#include "toplevel.hpp"

using namespace qs::windows::capture;

namespace qs::wayland::screencopy {

namespace {
Q_LOGGING_CATEGORY(logScreencopy, "quickshell.windows.screencopy", QtWarningMsg);

constexpr int LIVE_FPS = 30;

} // namespace

class CaptureRenderResources {
public:
	CaptureRenderResources() = default;
	~CaptureRenderResources() { this->release(); }
	Q_DISABLE_COPY_MOVE(CaptureRenderResources);

	void attachNode(QSGSimpleTextureNode* node) { this->node = node; }
	void detachNode(QSGSimpleTextureNode* node) {
		if (this->node == node) this->node = nullptr;
	}

	void release() {
		this->imported.release();
		if (this->texture != nullptr) {
			this->texture->Release();
			this->texture = nullptr;
		}
		this->reader.close();
		this->size = QSize();
		this->format = DXGI_FORMAT_UNKNOWN;
		this->serial = 0;
	}

	[[nodiscard]] quint64 beginRelease() { return ++this->releaseGeneration; }
	void retain() { ++this->releaseGeneration; }
	[[nodiscard]] bool releaseApplies(quint64 generation) const {
		return this->releaseGeneration == generation;
	}

	SharedFrameReader reader;
	CaptureTexture imported;
	ID3D11Texture2D* texture = nullptr;
	QSize size;
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	quint64 serial = 0;
	bool warnedApi = false;

private:
	QSGSimpleTextureNode* node = nullptr;
	std::atomic<quint64> releaseGeneration = 0;
};

namespace {

class CaptureNode: public QSGSimpleTextureNode {
public:
	CaptureNode(QQuickWindow* window, std::shared_ptr<CaptureRenderResources> resources)
	    : window(window)
	    , resources(std::move(resources)) {
		this->setFiltering(QSGTexture::Linear);
		this->setOwnsTexture(false);
		this->resources->attachNode(this);
	}

	~CaptureNode() override {
		this->resources->detachNode(this);
		this->resources->release();
	}

	Q_DISABLE_COPY_MOVE(CaptureNode);

	[[nodiscard]] bool hasTexture() const { return this->resources->imported.hasTexture(); }

	bool sync(const std::shared_ptr<SharedFrame>& frame, quint64 serial) {
		if (!frame) return true;

		auto& res = *this->resources;
		auto* ri = this->window->rendererInterface();
		if (ri->graphicsApi() != QSGRendererInterface::Direct3D11) {
			if (!res.warnedApi) {
				res.warnedApi = true;
				qCWarning(logScreencopy) << "ScreencopyView needs the Direct3D 11 scene graph backend; got"
				                         << ri->graphicsApi();
			}
			return true;
		}

		auto* device = static_cast<ID3D11Device*>(ri->getResource(this->window, QSGRendererInterface::DeviceResource));
		auto* context = static_cast<ID3D11DeviceContext*>(
		    ri->getResource(this->window, QSGRendererInterface::DeviceContextResource)
		);
		if (device == nullptr || context == nullptr) return true;

		if (frame != res.reader.frame()) {
			if (!res.reader.open(device, frame)) return true;

			if (res.texture == nullptr || res.size != frame->size || res.format != frame->format) {
				res.imported.release();
				if (res.texture != nullptr) res.texture->Release();
				res.texture = nullptr;

				D3D11_TEXTURE2D_DESC desc {};
				desc.Width = static_cast<UINT>(frame->size.width());
				desc.Height = static_cast<UINT>(frame->size.height());
				desc.MipLevels = 1;
				desc.ArraySize = 1;
				desc.Format = frame->format;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

				auto hr = device->CreateTexture2D(&desc, nullptr, &res.texture);
				if (FAILED(hr)) {
					qCWarning(logScreencopy) << "CreateTexture2D on the scene graph device failed:" << Qt::hex << hr;
					return true;
				}

				if (!res.imported.create(this->window->rhi(), res.texture, frame->size, frame->format)) {
					qCWarning(logScreencopy) << "Importing the capture texture failed for" << Qt::hex
					                         << static_cast<quint32>(frame->format);
					res.texture->Release();
					res.texture = nullptr;
					return true;
				}

				res.size = frame->size;
				res.format = frame->format;
				this->setTexture(res.imported.texture());
			}

			res.serial = 0;
		}

		if (serial == res.serial || res.texture == nullptr) return true;
		if (!res.reader.copyTo(context, res.texture)) return false;

		res.serial = serial;
		this->markDirty(QSGNode::DirtyMaterial);
		return true;
	}

private:
	QQuickWindow* window;
	std::shared_ptr<CaptureRenderResources> resources;
};

class ReleaseRenderResourcesJob: public QRunnable {
public:
	ReleaseRenderResourcesJob(std::shared_ptr<CaptureRenderResources> resources, quint64 generation)
	    : resources(std::move(resources))
	    , generation(generation) {}

	void run() override {
		if (this->resources->releaseApplies(this->generation)) this->resources->release();
	}

private:
	std::shared_ptr<CaptureRenderResources> resources;
	quint64 generation;
};

void scheduleCaptureRelease(
    const std::shared_ptr<CaptureRenderResources>& resources,
    QQuickWindow* window,
    quint64 generation
) {
	if (window == nullptr) {
		if (resources->releaseApplies(generation)) resources->release();
		return;
	}

	window->scheduleRenderJob(
	    new ReleaseRenderResourcesJob(resources, generation),
	    QQuickWindow::BeforeSynchronizingStage
	);
	window->update();

	if (!window->isVisible() || (window->windowStates() & Qt::WindowMinimized) != 0) {
		QTimer::singleShot(50, [resources, generation] {
			if (resources->releaseApplies(generation)) resources->release();
		});
	}
}

} // namespace

ScreencopyView::ScreencopyView(QQuickItem* parent): QQuickItem(parent) {
	this->mRenderResources = std::make_shared<CaptureRenderResources>();
	this->bImplicitSize.setBinding([this] {
		auto constraint = this->bConstraintSize.value();
		auto size = this->bSourceSize.value().toSizeF();

		if (constraint.width() != 0 && constraint.height() != 0) {
			size.scale(constraint.width(), constraint.height(), Qt::KeepAspectRatio);
		} else if (constraint.width() != 0) {
			size = QSizeF(constraint.width(), size.height() / constraint.width());
		} else if (constraint.height() != 0) {
			size = QSizeF(size.width() / constraint.height(), constraint.height());
		}

		return size;
	});
}

ScreencopyView::~ScreencopyView() { delete this->mHandle; }

void ScreencopyView::setCaptureSource(QObject* captureSource) {
	if (captureSource == this->mCaptureSource) return;
	auto hadContext = this->mHandle != nullptr;
	this->destroyContext(false);

	if (this->mCaptureSource) {
		QObject::disconnect(this->mCaptureSource, nullptr, this, nullptr);
	}

	this->mCaptureSource = captureSource;

	if (captureSource) {
		QObject::connect(
		    captureSource,
		    &QObject::destroyed,
		    this,
		    &ScreencopyView::onCaptureSourceDestroyed
		);

		if (this->completed) this->createContext();
	}

	if (hadContext) this->update();
	emit this->captureSourceChanged();
}

void ScreencopyView::onCaptureSourceDestroyed() {
	this->mCaptureSource = nullptr;
	this->destroyContext();
}

void ScreencopyView::setPaintCursors(bool paintCursors) {
	if (paintCursors == this->mPaintCursors) return;
	this->mPaintCursors = paintCursors;
	if (this->mHandle) this->mHandle->setCursor(paintCursors);
	emit this->paintCursorsChanged();
}

void ScreencopyView::setLive(bool live) {
	if (live == this->mLive) return;
	this->mLive = live;

	if (this->mHandle) {
		if (this->mToneMapHdr && qobject_cast<QuickshellScreenInfo*>(this->mCaptureSource)) {
			this->createContext();
		} else {
			this->mHandle->setLive(live);
			if (live) this->wantFrame = true;
			this->syncSession();
		}
	}

	emit this->liveChanged();
}

void ScreencopyView::setToneMapHdr(bool enabled) {
	if (enabled == this->mToneMapHdr) return;
	this->mToneMapHdr = enabled;
	if (this->completed && !this->mLive
	    && qobject_cast<QuickshellScreenInfo*>(this->mCaptureSource))
		this->createContext();
	emit this->toneMapHdrChanged();
}

void ScreencopyView::createContext() {
	this->destroyContext(false);

	CaptureTarget target;

	if (auto* screen = qobject_cast<QuickshellScreenInfo*>(this->mCaptureSource)) {
		if (screen->screen != nullptr) target.monitor = qs::windows::monitorForScreen(screen->screen);
	} else if (auto* toplevel = qobject_cast<toplevel::Toplevel*>(this->mCaptureSource)) {
		if (toplevel->window() != nullptr) target.window = toplevel->window()->hwnd();
		this->toplevel = toplevel;
	}

	if (!target.valid()) {
		this->toplevel = nullptr;
		qmlWarning(this) << "Capture source set to non captureable object.";
		return;
	}

	CaptureOptions options;
	options.cursor = this->mPaintCursors;
	options.live = this->mLive;
	options.maxFps = LIVE_FPS;
	options.toneMapHdr = this->mToneMapHdr;

	this->mHandle = new CaptureHandle(target, options, this);

	QObject::connect(this->mHandle, &CaptureHandle::frameReady, this, &ScreencopyView::onFrameReady);
	QObject::connect(this->mHandle, &CaptureHandle::stopped, this, &ScreencopyView::onCaptureStopped);

	if (this->toplevel) {
		QObject::connect(
		    this->toplevel,
		    &toplevel::Toplevel::minimizedChanged,
		    this,
		    &ScreencopyView::syncSession
		);
	}

	this->wantFrame = true;
	this->syncSession();
}

void ScreencopyView::destroyContext(bool update) {
	auto hadContext = this->mHandle != nullptr;

	if (this->toplevel) {
		QObject::disconnect(this->toplevel, nullptr, this, nullptr);
		this->toplevel = nullptr;
	}

	if (this->mHandle) {
		this->mHandle->stop();
		QObject::disconnect(this->mHandle, nullptr, this, nullptr);
		this->mHandle->deleteLater();
		this->mHandle = nullptr;
	}

	this->wantFrame = false;
	this->mHasFrame = false;
	this->bHasContent = false;
	this->bSourceSize = QSize();
	if (hadContext && update) this->update();
}

void ScreencopyView::releaseHiddenCapture() {
	if (!this->mHandle) return;

	const auto hadFrame = this->mHasFrame || this->mHandle->latestFrame() != nullptr;
	this->mHandle->releaseLatestFrame();
	if (!hadFrame) return;

	this->mHasFrame = false;
	this->bHasContent = false;
	this->setFlag(QQuickItem::ItemHasContents, false);
	if (!this->mLive) this->wantFrame = true;

	auto resources = this->mRenderResources;
	const auto generation = resources->beginRelease();
	scheduleCaptureRelease(resources, this->window(), generation);
}

#ifdef QS_TEST
void ScreencopyView::installHandleForTesting(qs::windows::capture::CaptureHandle* handle) {
	this->mHandle = handle;
	if (handle != nullptr && handle->parent() == nullptr) handle->setParent(this);
	this->completed = true;
}

bool ScreencopyView::renderTexturePresentForTesting() const {
	return this->mRenderResources != nullptr
	    && (this->mRenderResources->texture != nullptr || this->mRenderResources->imported.hasTexture());
}
#endif

void ScreencopyView::releaseResources() {
	if (this->mRenderResources) {
		const auto generation = this->mRenderResources->beginRelease();
		scheduleCaptureRelease(this->mRenderResources, this->window(), generation);
	}
	QQuickItem::releaseResources();
}

void ScreencopyView::captureFrame() {
	if (!this->mHandle) {
		qmlWarning(this) << "Cannot capture frame, as no recording context is ready.";
		return;
	}

	if (this->mLive) return;
	this->wantFrame = true;
	this->syncSession();
}

void ScreencopyView::syncSession() {
	if (!this->mHandle) return;

	auto minimized = this->toplevel != nullptr && this->toplevel->minimized();
	auto* window = this->window();
	const auto hostMinimized = window != nullptr && (window->windowStates() & Qt::WindowMinimized) != 0;
	auto shown = this->isVisible() && window != nullptr && window->isVisible() && !hostMinimized;
	auto active = this->completed && shown && !minimized && (this->mLive || this->wantFrame);

	if (active) this->mHandle->start();
	else this->mHandle->stop();

	if (!shown || minimized) this->releaseHiddenCapture();
	else this->mRenderResources->retain();

	this->bHasContent = this->mHasFrame && !minimized;
}

void ScreencopyView::onFrameReady() {
	if (!this->mHandle) return;

	auto frame = this->mHandle->latestFrame();
	if (!frame) return;

	this->wantFrame = false;
	this->mHasFrame = true;
	this->bSourceSize = frame->size;
	this->setFlag(QQuickItem::ItemHasContents);
	this->update();
	this->syncSession();
}

void ScreencopyView::onCaptureStopped(bool error) {
	if (error) qmlWarning(this) << "Capture failed; see the quickshell.windows.capture log.";
	this->destroyContext();
	emit this->stopped();
}

void ScreencopyView::componentComplete() {
	this->QQuickItem::componentComplete();
	this->completed = true;
	if (this->mCaptureSource) this->createContext();
}

void ScreencopyView::watchWindow(QQuickWindow* window) {
	if (window == this->watchedWindow) return;

	if (this->watchedWindow) {
		QObject::disconnect(this->watchedWindow, nullptr, this, nullptr);
	}

	this->watchedWindow = window;

	if (window) {
		QObject::connect(window, &QWindow::visibleChanged, this, &ScreencopyView::syncSession);
		QObject::connect(window, &QWindow::windowStateChanged, this, &ScreencopyView::syncSession);
	}
}

void ScreencopyView::itemChange(ItemChange change, const ItemChangeData& value) {
	this->QQuickItem::itemChange(change, value);

	if (change == QQuickItem::ItemVisibleHasChanged) {
		this->syncSession();
	} else if (change == QQuickItem::ItemSceneChange) {
		this->watchWindow(value.window);
		this->syncSession();
	}
}

void ScreencopyView::queueSceneUpdate() {
	if (this->sceneUpdatePending.exchange(true)) return;
	QMetaObject::invokeMethod(this, [this] {
		this->sceneUpdatePending.store(false);
		if (!this->mHandle || !this->mHasFrame) this->setFlag(QQuickItem::ItemHasContents, false);
		else if (this->isVisible()) this->update();
	}, Qt::QueuedConnection);
}

QSGNode* ScreencopyView::updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData* /*unused*/) {
	if (!this->mHandle || !this->mHasFrame) {
		delete oldNode;
		this->queueSceneUpdate();
		return nullptr;
	}

	auto* node = static_cast<CaptureNode*>(oldNode); // NOLINT
	if (!node) node = new CaptureNode(this->window(), this->mRenderResources);

	quint64 serial = 0;
	auto frame = this->mHandle->latestFrame(&serial);

	if (!node->sync(frame, serial)) this->queueSceneUpdate();

	if (!node->hasTexture()) {
		delete node;
		return nullptr;
	}

	node->setRect(this->boundingRect());
	return node;
}

void ScreencopyView::updateImplicitSize() {
	auto size = this->bImplicitSize.value();
	this->setImplicitSize(size.width(), size.height());
}

} // namespace qs::wayland::screencopy
