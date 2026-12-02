#include "capture.hpp"
#include "capture_color.hpp"
#include "capture_device.hpp"
#include "capture_dimensions.hpp"
#include "capture_format.hpp"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>

#include <qt_windows.h>

#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <inspectable.h>
#include <unknwn.h>

#include <qcoreapplication.h>
#include <qimage.h>
#include <qlist.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qmetaobject.h>
#include <qobject.h>
#include <qthread.h>
#include <qtimer.h>
#include <qtenvironmentvariables.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using winrt::Windows::Foundation::TimeSpan;
using winrt::Windows::Foundation::Metadata::ApiInformation;
using winrt::Windows::Graphics::SizeInt32;
using winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus;
using DxgiInterfaceAccess = ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;

namespace qs::windows::capture {

namespace {
Q_LOGGING_CATEGORY(logCapture, "quickshell.windows.capture", QtWarningMsg);

constexpr int POOL_BUFFERS = 2;
constexpr int HDR_STILL_POOL_BUFFERS = 1;
constexpr auto HDR_STILL_TIMEOUT = std::chrono::milliseconds(750);
constexpr auto HDR_FALLBACK_TIMEOUT = std::chrono::milliseconds(1250);

constexpr UINT64 KEY_PRODUCER = 0;
constexpr UINT64 KEY_CONSUMER = 1;

QString hresultString(const winrt::hresult_error& e) {
	return QString("0x%1 %2")
	    .arg(static_cast<quint32>(e.code().value), 8, 16, QChar('0'))
	    .arg(QString::fromWCharArray(e.message().c_str()));
}

template <typename T>
winrt::com_ptr<T> textureOf(const IDirect3DSurface& surface) {
	auto access = surface.as<DxgiInterfaceAccess>();
	winrt::com_ptr<T> result;
	winrt::check_hresult(access->GetInterface(winrt::guid_of<T>(), result.put_void()));
	return result;
}

bool sizeEquals(const SizeInt32& a, const SizeInt32& b) {
	return a.Width == b.Width && a.Height == b.Height;
}

} // namespace

SharedFrameReader::~SharedFrameReader() { this->close(); }

void SharedFrameReader::close() {
	if (this->mutex != nullptr) this->mutex->Release();
	if (this->opened != nullptr) this->opened->Release();
	this->mutex = nullptr;
	this->opened = nullptr;
	this->mFrame = nullptr;
}

bool SharedFrameReader::open(ID3D11Device* device, const std::shared_ptr<SharedFrame>& frame) {
	this->close();
	if (!frame || frame->handle == nullptr) return false;

	ID3D11Device1* device1 = nullptr;
	auto hr = device->QueryInterface(IID_PPV_ARGS(&device1));
	if (FAILED(hr)) {
		qCWarning(logCapture) << "Consumer device is not a D3D11.1 device:" << Qt::hex << hr;
		return false;
	}

	hr = device1->OpenSharedResource1(frame->handle, IID_PPV_ARGS(&this->opened));
	device1->Release();

	if (SUCCEEDED(hr)) hr = this->opened->QueryInterface(IID_PPV_ARGS(&this->mutex));

	if (FAILED(hr)) {
		qCWarning(logCapture) << "Opening the shared frame on the consumer device failed:" << Qt::hex
		                      << hr;
		this->close();
		return false;
	}

	this->mFrame = frame;
	return true;
}

bool SharedFrameReader::copyTo(ID3D11DeviceContext* context, ID3D11Texture2D* dest) {
	if (this->mutex == nullptr) return false;

	auto hr = this->mutex->AcquireSync(KEY_CONSUMER, 0);
	if (hr != S_OK) hr = this->mutex->AcquireSync(KEY_PRODUCER, 0);
	if (hr != S_OK) return false;

	context->CopyResource(dest, this->opened);
	this->mutex->ReleaseSync(KEY_PRODUCER);
	context->Flush();
	return true;
}

class CaptureWorker: public QObject {
	Q_OBJECT;

public:
	explicit CaptureWorker(const CaptureDevice::Source& deviceSource = {})
	    : idleReleaseTimer(new QTimer(this))
	    , mDevice(deviceSource) {
		this->idleReleaseTimer->setSingleShot(true);
		QObject::connect(this->idleReleaseTimer, &QTimer::timeout, this, [this] {
			if (this->activeSessions == 0 && this->activeMonitorGrabs == 0) this->mDevice.release();
		});
	}
	~CaptureWorker() override = default;
	Q_DISABLE_COPY_MOVE(CaptureWorker);

	[[nodiscard]] bool ready() const { return this->mReady; }
	[[nodiscard]] const winrt::com_ptr<ID3D11Device>& device() const { return this->mDevice.d3d(); }
	[[nodiscard]] const winrt::com_ptr<ID3D11DeviceContext>& context() const {
		return this->mDevice.context();
	}
	[[nodiscard]] const IDirect3DDevice& winrtDevice() const { return this->mDevice.winrtDevice(); }

	GraphicsCaptureItem createItem(const CaptureTarget& target);
	bool configure(const GraphicsCaptureSession& session, const CaptureOptions& options);

	QImage grabMonitor(HMONITOR monitor, int timeoutMs);

	// A capture request gets a working device: one that reports a removal reason
	// is released first, and a missing one is created.
	bool prepareDevice();
	// Releases the device when result, or the device itself, reports a removal.
	void recoverIfRemoved(HRESULT result);
	// Stops every session's frame pool and releases the dead device. The next
	// capture request creates a new device, frame pool and session. Idempotent,
	// so a second failure from the same removed device does nothing. A recovery
	// queued from a failed device names the device generation it failed on, so
	// it never releases a replacement created in the meantime.
	void recoverDevice(HRESULT reason, quint64 generation);
	[[nodiscard]] quint64 deviceGeneration() const { return this->mDevice.generation(); }

	void registerSession(CaptureSession* session) { this->sessions.append(session); }
	void unregisterSession(CaptureSession* session) { this->sessions.removeOne(session); }

	void noteSessionStarted();
	void noteSessionStopped();
	void noteMonitorGrabStarted();
	void noteMonitorGrabFinished();
	void scheduleIdleRelease();
	[[nodiscard]] int idleReleaseDelayMs() const;

#ifdef QS_TEST
	void setIdleReleaseDelayMsForTesting(int ms);
	[[nodiscard]] bool idleReleaseTimerActiveForTesting() const { return this->idleReleaseTimer->isActive(); }
#endif

public slots:
	void start();
	void shutdown();

private:
	bool mReady = false;
	QTimer* idleReleaseTimer = nullptr;
	int activeSessions = 0;
	int activeMonitorGrabs = 0;
	bool apartment = false;
	bool borderless = false;
	bool hasBorderProperty = false;
	bool hasCursorProperty = false;
	bool hasMinUpdateInterval = false;
	CaptureDevice mDevice;
	QList<CaptureSession*> sessions;
};

namespace {
#ifdef QS_TEST
int& idleReleaseDelayOverride() {
	static int value = -1;
	return value;
}
#endif
} // namespace

int CaptureWorker::idleReleaseDelayMs() const {
#ifdef QS_TEST
	if (idleReleaseDelayOverride() >= 0) return idleReleaseDelayOverride();
#endif
	if (qEnvironmentVariableIsSet("QS_CAPTURE_IDLE_RELEASE_MS")) {
		return qEnvironmentVariableIntValue("QS_CAPTURE_IDLE_RELEASE_MS");
	}
	return 20000;
}

#ifdef QS_TEST
void CaptureWorker::setIdleReleaseDelayMsForTesting(int ms) { idleReleaseDelayOverride() = ms; }
#endif

void CaptureWorker::scheduleIdleRelease() {
	if (this->activeSessions != 0 || this->activeMonitorGrabs != 0) return;
	const auto delay = this->idleReleaseDelayMs();
	if (delay < 0 || !this->mDevice.present()) return;
	this->idleReleaseTimer->start(delay);
}

void CaptureWorker::noteSessionStarted() {
	++this->activeSessions;
	this->idleReleaseTimer->stop();
}

void CaptureWorker::noteSessionStopped() {
	if (this->activeSessions > 0) --this->activeSessions;
	this->scheduleIdleRelease();
}

void CaptureWorker::noteMonitorGrabStarted() {
	++this->activeMonitorGrabs;
	this->idleReleaseTimer->stop();
}

void CaptureWorker::noteMonitorGrabFinished() {
	if (this->activeMonitorGrabs > 0) --this->activeMonitorGrabs;
	this->scheduleIdleRelease();
}

bool CaptureWorker::prepareDevice() {
	if (auto reason = this->mDevice.removedReason(); reason != S_OK) {
		this->recoverDevice(reason, this->mDevice.generation());
	}

	if (!this->mDevice.ensure()) {
		qCWarning(logCapture) << "Capture device creation failed:" << Qt::hex
		                      << static_cast<quint32>(this->mDevice.error());
		return false;
	}

	if (auto multithread = this->mDevice.context().try_as<ID3D11Multithread>()) {
		multithread->SetMultithreadProtected(TRUE);
	}

	return true;
}

void CaptureWorker::recoverIfRemoved(HRESULT result) {
	auto reason = captureRemovalReason(this->mDevice, result);
	if (reason != S_OK) this->recoverDevice(reason, this->mDevice.generation());
}

void CaptureWorker::start() {
	try {
		winrt::init_apartment(winrt::apartment_type::multi_threaded);
		this->apartment = true;
	} catch (const winrt::hresult_error& e) {
		qCWarning(logCapture) << "init_apartment(multi_threaded) failed:" << hresultString(e);
		return;
	}

	try {
		if (!GraphicsCaptureSession::IsSupported()) {
			qCWarning(logCapture) << "Windows.Graphics.Capture is not supported on this system.";
			return;
		}
	} catch (const winrt::hresult_error& e) {
		qCWarning(logCapture) << "GraphicsCaptureSession::IsSupported failed:" << hresultString(e);
		return;
	}

	if (!this->prepareDevice()) return;

	const auto sessionClass = L"Windows.Graphics.Capture.GraphicsCaptureSession";
	try {
		this->hasBorderProperty = ApiInformation::IsPropertyPresent(sessionClass, L"IsBorderRequired");
		this->hasCursorProperty =
		    ApiInformation::IsPropertyPresent(sessionClass, L"IsCursorCaptureEnabled");
		this->hasMinUpdateInterval =
		    ApiInformation::IsPropertyPresent(sessionClass, L"MinUpdateInterval");
	} catch (const winrt::hresult_error& e) {
		qCWarning(logCapture) << "ApiInformation queries failed:" << hresultString(e);
	}

	if (this->hasBorderProperty
	    && ApiInformation::IsTypePresent(L"Windows.Graphics.Capture.GraphicsCaptureAccess"))
	{
		try {
			auto status =
			    GraphicsCaptureAccess::RequestAccessAsync(GraphicsCaptureAccessKind::Borderless).get();
			this->borderless = status == AppCapabilityAccessStatus::Allowed;
			qCInfo(logCapture) << "Borderless capture access:" << static_cast<int>(status)
			                   << (this->borderless ? "(allowed)" : "(not allowed)");
		} catch (const winrt::hresult_error& e) {
			qCWarning(logCapture) << "RequestAccessAsync(Borderless) failed:" << hresultString(e);
		}
	}

	qCInfo(logCapture) << "Capture worker ready; MinUpdateInterval" << this->hasMinUpdateInterval
	                   << "cursor" << this->hasCursorProperty;
	this->mReady = true;
	this->scheduleIdleRelease();
}

GraphicsCaptureItem CaptureWorker::createItem(const CaptureTarget& target) {
	auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	GraphicsCaptureItem item {nullptr};

	if (target.window != nullptr) {
		winrt::check_hresult(
		    factory->CreateForWindow(target.window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item))
		);
	} else {
		winrt::check_hresult(
		    factory->CreateForMonitor(target.monitor, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item))
		);
	}

	return item;
}

bool CaptureWorker::configure(const GraphicsCaptureSession& session, const CaptureOptions& options) {
	if (this->hasBorderProperty) {
		try {
			session.IsBorderRequired(false);
		} catch (const winrt::hresult_error& e) {
			static bool warned = false;
			if (!warned) {
				warned = true;
				qCWarning(logCapture) << "IsBorderRequired(false) refused:" << hresultString(e);
			}
		}
	}

	if (this->hasCursorProperty) {
		try {
			session.IsCursorCaptureEnabled(options.cursor);
		} catch (const winrt::hresult_error& e) {
			qCWarning(logCapture) << "IsCursorCaptureEnabled failed:" << hresultString(e);
		}
	}

	if (options.live && options.maxFps > 0 && this->hasMinUpdateInterval) {
		try {
			session.MinUpdateInterval(std::chrono::milliseconds(1000 / options.maxFps));
			return true;
		} catch (const winrt::hresult_error& e) {
			qCWarning(logCapture) << "MinUpdateInterval failed:" << hresultString(e);
		}
	}

	return false;
}

QImage CaptureWorker::grabMonitor(HMONITOR monitor, int timeoutMs) {
	if (!this->mReady || timeoutMs <= 0) return {};

	struct GrabActivity {
		CaptureWorker& worker;
		explicit GrabActivity(CaptureWorker& worker): worker(worker) { this->worker.noteMonitorGrabStarted(); }
		~GrabActivity() { this->worker.noteMonitorGrabFinished(); }
	} activity(*this);

	if (!this->prepareDevice()) return {};

	struct Grab {
		std::mutex mutex;
		std::condition_variable cv;
		bool done = false;
		HRESULT error = S_OK;
		QImage image;
	};

	auto grab = std::make_shared<Grab>();
	const auto generation = this->mDevice.generation();

	try {
		auto item = this->createItem({.monitor = monitor});
		const auto poolSize = item.Size();
		size_t rowBytes = 0;
		if (auto status = oneShotLayout(poolSize, rowBytes); status != OneShotStatus::Ready) {
			qCWarning(logCapture) << "Monitor capture rejected:" << oneShotStatusName(status);
			return {};
		}

		Direct3D11CaptureFramePool pool {nullptr};
		const FrameFormat* format = nullptr;
		winrt::hresult lastError {};
		auto choice = chooseFrameFormat([&](const FrameFormat& candidate) {
			pool = tryCreateFramePool(this->mDevice.winrtDevice(), candidate, 1, poolSize, &lastError);
			if (!pool) return false;
			format = &candidate;
			return true;
		});

		if (!choice.valid()) {
			qCWarning(logCapture) << "Monitor capture has no supported SDR frame format; last error:"
			                      << Qt::hex << lastError.value;
			return {};
		}

		auto session = pool.CreateCaptureSession(item);
		this->configure(session, {.cursor = false, .live = false});

		auto device = this->mDevice.d3d();
		auto context = this->mDevice.context();

		auto token = pool.FrameArrived([grab, device, context, format, poolSize](
		                                   auto const& sender,
		                                   auto const&
		                               ) {
			std::lock_guard lock(grab->mutex);
			if (grab->done) return;

			try {
				auto frame = sender.TryGetNextFrame();
				if (!frame) return;

				auto content = frame.ContentSize();
				auto source = textureOf<ID3D11Texture2D>(frame.Surface());

				struct Readback {
					winrt::com_ptr<ID3D11Device> device;
					winrt::com_ptr<ID3D11DeviceContext> context;
					winrt::com_ptr<ID3D11Texture2D> source;
					winrt::com_ptr<ID3D11Texture2D> staging;

					D3D11_TEXTURE2D_DESC description() const {
						D3D11_TEXTURE2D_DESC desc {};
						this->source->GetDesc(&desc);
						return desc;
					}

					void copy(const D3D11_TEXTURE2D_DESC& desc, const D3D11_BOX& box) {
						winrt::check_hresult(
						    this->device->CreateTexture2D(&desc, nullptr, this->staging.put())
						);
						this->context->CopySubresourceRegion(
						    this->staging.get(),
						    0,
						    0,
						    0,
						    0,
						    this->source.get(),
						    0,
						    &box
						);
					}

					D3D11_MAPPED_SUBRESOURCE map() {
						D3D11_MAPPED_SUBRESOURCE mapped {};
						winrt::check_hresult(
						    this->context->Map(this->staging.get(), 0, D3D11_MAP_READ, 0, &mapped)
						);
						return mapped;
					}

					void unmap() { this->context->Unmap(this->staging.get(), 0); }
				};

				Readback readback {.device = device, .context = context, .source = source, .staging = {}};
				auto result = readOneShotFrame(poolSize, content, *format, readback);
				frame.Close();
				if (result.status == OneShotStatus::Ready) {
					grab->image = std::move(result.image);
				} else {
					qCWarning(logCapture) << "Monitor frame rejected; retry capture:"
					                      << oneShotStatusName(result.status);
				}
			} catch (const winrt::hresult_error& e) {
				grab->error = e.code().value;
				qCWarning(logCapture) << "Monitor readback failed:" << hresultString(e);
			}

			grab->done = true;
			grab->cv.notify_all();
		});

		session.StartCapture();

		{
			std::unique_lock lock(grab->mutex);
			grab->cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return grab->done; });
			grab->done = true;
		}

		pool.FrameArrived(token);
		session.Close();
		pool.Close();
	} catch (const winrt::hresult_error& e) {
		qCWarning(logCapture) << "Monitor capture failed:" << hresultString(e);
		this->recoverIfRemoved(e.code().value);
	}

	HRESULT error = S_OK;
	QImage image;
	{
		std::lock_guard lock(grab->mutex);
		grab->done = true;
		error = grab->error;
		image = std::move(grab->image);
	}

	// Callback failures reach recovery only after its pool/session are closed.
	// Never recover a replacement device from an earlier generation's failure.
	if (FAILED(error) && recoveryStillApplies(this->mDevice, generation)) {
		this->recoverIfRemoved(error);
	}

	return image;
}

struct SessionCore {
	std::mutex mutex;

	CaptureTarget target;
	CaptureOptions options;

	CaptureHandle* handle = nullptr;
	CaptureSession* session = nullptr;

	bool running = false;
	bool countsAsActive = false;
	bool throttleFallback = false;
	bool hasLastTime = false;
	TimeSpan lastTime {};

	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	IDirect3DDevice winrtDevice {nullptr};
	// The capture device generation this session was built on.
	quint64 generation = 0;

	GraphicsCaptureItem item {nullptr};
	Direct3D11CaptureFramePool pool {nullptr};
	GraphicsCaptureSession captureSession {nullptr};
	const FrameFormat* format = &SDR_FRAME_FORMAT;
	std::unique_ptr<HdrStillConverter> hdrConverter;
	quint64 attempt = 0;
	winrt::event_token frameToken {};
	winrt::event_token closedToken {};
	SizeInt32 poolSize {};

	std::shared_ptr<SharedFrame> slot;
	QSize slotFailedSize;
	std::shared_ptr<SharedFrame> latest;
	quint64 serial = 0;
};

class CaptureSession: public QObject {
	Q_OBJECT;

public:
	explicit CaptureSession(std::shared_ptr<SessionCore> core): core(std::move(core)) {
		this->core->session = this;
	}

	~CaptureSession() override {
		this->stop();
		CaptureThread::instance()->worker()->unregisterSession(this);
		std::lock_guard lock(this->core->mutex);
		this->core->session = nullptr;
	}

	Q_DISABLE_COPY_MOVE(CaptureSession);

public slots:
	void start();
	void stop();
	void setCursor(bool cursor);
	void setLive(bool live);

public:
	// Stops a session after a device loss and tells its handle the session is
	// over. Only a session that was running on the lost device is notified: a
	// request still starting (it called prepareDevice()) creates the replacement
	// and must not be told it stopped.
	void stopAfterDeviceLoss() {
		bool wasRunning = false;
		{
			std::lock_guard lock(this->core->mutex);
			wasRunning = this->core->running;
		}
		this->stop();
		if (wasRunning) CaptureSession::notifyStopped(*this->core, true);
	}

private:
	void startAttempt(bool allowHdr);
	void failAttempt(HRESULT error, bool trySdr);
	static void onFrameArrived(
	    const std::shared_ptr<SessionCore>& core,
	    const Direct3D11CaptureFramePool& sender,
	    quint64 attempt
	);
	static void onClosed(const std::shared_ptr<SessionCore>& core, quint64 attempt);
	static void notifyStopped(SessionCore& core, bool error);

	std::shared_ptr<SessionCore> core;
	bool registered = false;
};

void CaptureSession::start() { this->startAttempt(true); }

void CaptureSession::startAttempt(bool allowHdr) {
	auto& c = *this->core;
	auto* worker = CaptureThread::instance()->worker();

	CaptureOptions options;
	quint64 attempt;
	{
		std::lock_guard lock(c.mutex);
		if (c.running || c.pool) return;
		options = c.options;
		attempt = ++c.attempt;
	}

	if (!this->registered) {
		worker->registerSession(this);
		this->registered = true;
	}

	if (!worker->ready()) {
		qCWarning(logCapture) << "Capture requested but the capture worker is not ready.";
		CaptureSession::notifyStopped(c, true);
		return;
	}

	struct SessionActivity {
		CaptureWorker& worker;
		bool owned = true;
		explicit SessionActivity(CaptureWorker& worker): worker(worker) { this->worker.noteSessionStarted(); }
		~SessionActivity() {
			if (this->owned) this->worker.noteSessionStopped();
		}
		void release() { this->owned = false; }
	} activity(*worker);

	// After a GPU removal the worker has no device; this request creates the new
	// device, frame pool and session once.
	if (!worker->prepareDevice()) {
		CaptureSession::notifyStopped(c, true);
		return;
	}

	bool trySdr = false;
	try {
		auto item = worker->createItem(c.target);
		auto size = item.Size();

		Direct3D11CaptureFramePool pool {nullptr};
		const FrameFormat* format = nullptr;
		std::unique_ptr<HdrStillConverter> hdrConverter;
		winrt::hresult lastError {};

		if (allowHdr && wantsHdrStill(options.toneMapHdr, options.live, c.target.window, c.target.monitor)) {
			if (const auto color = hdrMonitorColor(c.target.monitor)) {
				trySdr = true;
				if (!color->hasWhiteLevel)
					qCInfo(logCapture) << "HDR still: no unambiguous SDR white level; using 80 nits.";
				format = &HDR_STILL_INPUT_FORMAT;
				hdrConverter = std::make_unique<HdrStillConverter>();
				winrt::check_hresult(hdrConverter->initialize(worker->device().get(), color->whiteScale));
				pool = tryCreateFramePool(worker->winrtDevice(), *format, HDR_STILL_POOL_BUFFERS, size, &lastError);
				if (!pool) winrt::throw_hresult(lastError);
				qCInfo(logCapture) << "HDR still: FP16 WGC, SDR white scale" << color->whiteScale;
			}
		}

		if (!pool) {
			auto choice = chooseFrameFormat([&](const FrameFormat& candidate) {
				pool = tryCreateFramePool(worker->winrtDevice(), candidate, POOL_BUFFERS, size, &lastError);
				return static_cast<bool>(pool);
			});
			format = choice.format;
			if (!choice.valid()) {
				qCWarning(logCapture) << "Capture has no supported SDR frame format; last error:"
				                      << Qt::hex << lastError.value;
				winrt::throw_hresult(lastError);
			}
			if (choice.fallback) {
				qCWarning(logCapture) << "Capture format" << SDR_FRAME_FORMAT.name
				                      << "was rejected; falling back to" << format->name;
			}
		}

		auto session = pool.CreateCaptureSession(item);
		auto throttled = worker->configure(session, options);
		auto core = this->core;

		{
			std::lock_guard lock(c.mutex);
			c.device = worker->device();
			c.context = worker->context();
			c.winrtDevice = worker->winrtDevice();
			c.generation = worker->deviceGeneration();
			c.item = item;
			c.pool = pool;
			c.captureSession = session;
			c.format = format;
			c.hdrConverter = std::move(hdrConverter);
			if (!allowHdr) c.slotFailedSize = {};
			c.poolSize = size;
			c.throttleFallback = !throttled;
			c.hasLastTime = false;
			c.running = true;

			c.frameToken = pool.FrameArrived([core, attempt](auto const& sender, auto const&) {
				CaptureSession::onFrameArrived(core, sender, attempt);
			});

			c.closedToken = item.Closed([core, attempt](auto const&, auto const&) {
				CaptureSession::onClosed(core, attempt);
			});
		}

		{
			std::lock_guard lock(c.mutex);
			c.countsAsActive = true;
		}
		activity.release();
		session.StartCapture();
		if (trySdr || !allowHdr) {
			const auto timeout = trySdr ? HDR_STILL_TIMEOUT : HDR_FALLBACK_TIMEOUT;
			QTimer::singleShot(timeout, this, [this, attempt, trySdr] {
				{
					std::lock_guard lock(this->core->mutex);
					if (!this->core->running || this->core->attempt != attempt) return;
					this->core->running = false;
				}
				this->failAttempt(HRESULT_FROM_WIN32(WAIT_TIMEOUT), trySdr);
			});
		}
	} catch (const winrt::hresult_error& e) {
		qCWarning(logCapture) << "Starting capture failed:" << hresultString(e);
		this->failAttempt(e.code().value, trySdr);
	}
}

void CaptureSession::failAttempt(HRESULT error, bool trySdr) {
	auto* worker = CaptureThread::instance()->worker();
	const auto& device = worker->device();
	const auto lost = deviceRemovalResult(error) || (device && FAILED(device->GetDeviceRemovedReason()));
	this->stop();
	if (lost) {
		worker->recoverIfRemoved(error);
	} else if (trySdr) {
		qCWarning(logCapture) << "HDR still failed; trying legacy SDR capture:" << Qt::hex << error;
		this->startAttempt(false);
		return;
	}
	CaptureSession::notifyStopped(*this->core, true);
}

void CaptureSession::stop() {
	auto& c = *this->core;

	GraphicsCaptureItem item {nullptr};
	Direct3D11CaptureFramePool pool {nullptr};
	GraphicsCaptureSession session {nullptr};
	winrt::event_token frameToken {};
	winrt::event_token closedToken {};
	bool countedActive = false;

	{
		std::lock_guard lock(c.mutex);
		c.running = false;
		countedActive = c.countsAsActive;
		c.countsAsActive = false;
		item = std::move(c.item);
		pool = std::move(c.pool);
		session = std::move(c.captureSession);
		frameToken = c.frameToken;
		closedToken = c.closedToken;
		c.item = nullptr;
		c.pool = nullptr;
		c.captureSession = nullptr;
		c.slot = nullptr;
		c.hdrConverter.reset();
		c.winrtDevice = nullptr;
		c.device = nullptr;
		c.context = nullptr;
	}

	try {
		if (pool) pool.FrameArrived(frameToken);
		if (item) item.Closed(closedToken);
		if (session) session.Close();
		if (pool) pool.Close();
	} catch (const winrt::hresult_error& e) {
		qCWarning(logCapture) << "Stopping capture failed:" << hresultString(e);
	}

	if (countedActive) CaptureThread::instance()->worker()->noteSessionStopped();
}

void CaptureSession::setCursor(bool cursor) {
	auto& c = *this->core;
	GraphicsCaptureSession session {nullptr};

	{
		std::lock_guard lock(c.mutex);
		c.options.cursor = cursor;
		session = c.captureSession;
	}

	if (!session) return;

	try {
		session.IsCursorCaptureEnabled(cursor);
	} catch (const winrt::hresult_error& e) {
		qCWarning(logCapture) << "IsCursorCaptureEnabled failed:" << hresultString(e);
	}
}

void CaptureSession::setLive(bool live) {
	std::lock_guard lock(this->core->mutex);
	this->core->options.live = live;
	if (live && this->core->running) this->core->throttleFallback = true;
}

void CaptureSession::notifyStopped(SessionCore& core, bool error) {
	std::lock_guard lock(core.mutex);
	if (core.handle == nullptr) return;
	auto* handle = core.handle;
	QMetaObject::invokeMethod(handle, [handle, error] { handle->onSessionStopped(error); }, Qt::QueuedConnection);
}

void CaptureSession::onClosed(const std::shared_ptr<SessionCore>& core, quint64 attempt) {
	auto& c = *core;
	std::lock_guard lock(c.mutex);
	if (!c.running || c.attempt != attempt) return;
	c.running = false;

	if (c.session != nullptr) {
		QMetaObject::invokeMethod(c.session, &CaptureSession::stop, Qt::QueuedConnection);
	}

	if (c.handle != nullptr) {
		auto* handle = c.handle;
		QMetaObject::invokeMethod(handle, [handle] { handle->onSessionStopped(false); }, Qt::QueuedConnection);
	}
}

void CaptureSession::onFrameArrived(
    const std::shared_ptr<SessionCore>& core,
    const Direct3D11CaptureFramePool& sender,
    quint64 attempt
) {
	auto& c = *core;
	std::lock_guard lock(c.mutex);
	if (!c.running || c.attempt != attempt) return;

	try {
		auto frame = sender.TryGetNextFrame();
		if (!frame) return;

		auto content = frame.ContentSize();
		auto time = frame.SystemRelativeTime();
		auto published = false;

		auto throttle = c.options.live && c.throttleFallback && c.options.maxFps > 0 && c.hasLastTime
		             && (time - c.lastTime) < std::chrono::milliseconds(1000 / c.options.maxFps);

		if (!throttle && content.Width > 0 && content.Height > 0) {
			auto source = textureOf<ID3D11Texture2D>(frame.Surface());
			D3D11_TEXTURE2D_DESC desc {};
			source->GetDesc(&desc);

			auto fits = static_cast<UINT>(content.Width) <= desc.Width
			         && static_cast<UINT>(content.Height) <= desc.Height;

			if (fits) {
				auto size = QSize(content.Width, content.Height);
				const auto& outputFormat = c.hdrConverter ? HDR_STILL_OUTPUT_FORMAT : *c.format;
				if (!c.slot || c.slot->size != size || c.slot->format != outputFormat.dxgi) {
					c.slot = nullptr;
					if (c.hdrConverter || c.slotFailedSize != size) {
						c.slot = createSharedFrame(c.device.get(), content, outputFormat);
						if (!c.slot && c.hdrConverter) winrt::throw_hresult(E_FAIL);
						if (!c.slot) c.slotFailedSize = size;
					}
				}

				if (c.slot && c.slot->mutex->AcquireSync(KEY_PRODUCER, 0) == S_OK) {
					D3D11_BOX box {0, 0, 0, static_cast<UINT>(content.Width), static_cast<UINT>(content.Height), 1};
					if (c.hdrConverter) {
						auto hr = c.hdrConverter->convert(
						    c.device.get(), c.context.get(), source.get(), c.slot->texture, box.right, box.bottom
						);
						auto release = c.slot->mutex->ReleaseSync(SUCCEEDED(hr) ? KEY_CONSUMER : KEY_PRODUCER);
						winrt::check_hresult(hr);
						winrt::check_hresult(release);
					} else {
						c.context->CopySubresourceRegion(c.slot->texture, 0, 0, 0, 0, source.get(), 0, &box);
						c.slot->mutex->ReleaseSync(KEY_CONSUMER);
					}
					c.context->Flush();

					c.latest = c.slot;
					c.serial++;
					c.lastTime = time;
					c.hasLastTime = true;
					published = true;
				}
			}
		}

		frame.Close();

		if (!(published && c.hdrConverter) && !sizeEquals(content, c.poolSize)
		    && content.Width > 0 && content.Height > 0)
		{
			auto buffers = c.hdrConverter ? HDR_STILL_POOL_BUFFERS : POOL_BUFFERS;
			sender.Recreate(c.winrtDevice, c.format->pixel, buffers, content);
			c.poolSize = content;
		}

		if (!published) return;

		if (!c.options.live) {
			c.running = false;
			if (c.session != nullptr) {
				QMetaObject::invokeMethod(c.session, &CaptureSession::stop, Qt::QueuedConnection);
			}
		}

		if (c.handle != nullptr) {
			auto* handle = c.handle;
			auto live = c.options.live;
			QMetaObject::invokeMethod(handle, [handle, live] { handle->onFrame(live); }, Qt::QueuedConnection);
		}
	} catch (const winrt::hresult_error& e) {
		if (c.hdrConverter && c.session != nullptr) {
			c.running = false;
			auto* session = c.session;
			const auto error = e.code().value;
			QMetaObject::invokeMethod(session, [session, core, attempt, error] {
				{
					std::lock_guard lock(core->mutex);
					// A stopped or superseded attempt must never revive the capture.
					if (!core->pool || core->attempt != attempt) return;
				}
				session->failAttempt(error, true);
			}, Qt::QueuedConnection);
			return;
		}

		HRESULT reason = c.device != nullptr ? c.device->GetDeviceRemovedReason() : S_OK;
		if (reason == S_OK && deviceRemovalResult(e.code().value)) reason = e.code().value;

		if (reason == S_OK) {
			qCDebug(logCapture) << "Frame callback failed:" << hresultString(e);
			return;
		}

		// A removed device never recovers: stop this session and let the worker
		// release the device once every frame pool is closed. The next capture
		// request creates a new device, pool and session. This callback holds the
		// session lock, so the worker recovers after it returns.
		c.running = false;

		if (c.session != nullptr) {
			QMetaObject::invokeMethod(c.session, &CaptureSession::stop, Qt::QueuedConnection);
		}

		if (c.handle != nullptr) {
			auto* handle = c.handle;
			QMetaObject::invokeMethod(handle, [handle] { handle->onSessionStopped(true); }, Qt::QueuedConnection);
		}

		auto* worker = CaptureThread::instance()->worker();
		auto generation = c.generation;
		QMetaObject::invokeMethod(
		    worker,
		    [worker, reason, generation] { worker->recoverDevice(reason, generation); },
		    Qt::QueuedConnection
		);
	}
}

void CaptureWorker::recoverDevice(HRESULT reason, quint64 generation) {
	// A queued recovery names the device that failed. If a capture request
	// already replaced it, the replacement is healthy: leave it alone.
	if (!recoveryStillApplies(this->mDevice, generation)) return;

	// Frame pools and their sessions hold the dead device and would keep failing
	// on it, so they release it before it goes. Their handles must learn the
	// session is over, or they keep reporting it as running.
	for (auto* session: this->sessions) {
		session->stopAfterDeviceLoss();
	}

	this->mDevice.recover(reason);
}

void CaptureWorker::shutdown() {
	for (auto* session: this->sessions) {
		session->stop();
	}

	this->mReady = false;
	this->idleReleaseTimer->stop();
	this->activeSessions = 0;
	this->activeMonitorGrabs = 0;
	this->mDevice.release();

	if (this->apartment) {
		winrt::uninit_apartment();
		this->apartment = false;
	}
}

CaptureHandle::CaptureHandle(
    const CaptureTarget& target,
    const CaptureOptions& options,
    QObject* parent
)
    : QObject(parent)
    , core(std::make_shared<SessionCore>()) {
	this->core->target = target;
	this->core->options = options;
	this->core->handle = this;

	this->session = new CaptureSession(this->core);
	this->session->moveToThread(CaptureThread::instance()->thread());
}

CaptureHandle::~CaptureHandle() {
	{
		std::lock_guard lock(this->core->mutex);
		this->core->handle = nullptr;
	}

	this->session->deleteLater();
}

void CaptureHandle::start() {
	if (this->mRunning) return;
	this->mRunning = true;
	auto* session = this->session;
	QMetaObject::invokeMethod(session, &CaptureSession::start, Qt::QueuedConnection);
}

void CaptureHandle::stop() {
	if (!this->mRunning) return;
	this->mRunning = false;
	auto* session = this->session;
	QMetaObject::invokeMethod(session, &CaptureSession::stop, Qt::QueuedConnection);
}

void CaptureHandle::setCursor(bool cursor) {
	auto* session = this->session;
	QMetaObject::invokeMethod(session, [session, cursor] { session->setCursor(cursor); }, Qt::QueuedConnection);
}

void CaptureHandle::setLive(bool live) {
	auto* session = this->session;
	QMetaObject::invokeMethod(session, [session, live] { session->setLive(live); }, Qt::QueuedConnection);
}

std::shared_ptr<SharedFrame> CaptureHandle::latestFrame(quint64* serial) const {
	std::lock_guard lock(this->core->mutex);
	if (serial != nullptr) *serial = this->core->serial;
	return this->core->latest;
}

void CaptureHandle::releaseLatestFrame() {
	std::lock_guard lock(this->core->mutex);
	this->core->latest.reset();
}

#ifdef QS_TEST
void CaptureHandle::setLatestFrameForTesting(const std::shared_ptr<SharedFrame>& frame, quint64 serial) {
	std::lock_guard lock(this->core->mutex);
	this->core->latest = frame;
	this->core->serial = serial;
}
#endif

void CaptureHandle::onFrame(bool live) {
	if (!live) this->mRunning = false;
	emit this->frameReady();
}

void CaptureHandle::onSessionStopped(bool error) {
	if (!this->mRunning) return;
	this->mRunning = false;
	emit this->stopped(error);
}

CaptureThread* CaptureThread::instance() {
	static auto* instance = new CaptureThread(); // NOLINT
	return instance;
}

CaptureThread::CaptureThread() {
	this->mWorker = new CaptureWorker();
	this->mWorker->moveToThread(&this->mThread);
	this->mThread.setObjectName("quickshell-capture");

	QObject::connect(&this->mThread, &QThread::started, this->mWorker, &CaptureWorker::start);
	QObject::connect(&this->mThread, &QThread::finished, this->mWorker, &CaptureWorker::shutdown);

	if (auto* app = QCoreApplication::instance()) {
		QObject::connect(app, &QCoreApplication::aboutToQuit, this, [this] {
			this->mThread.quit();
			this->mThread.wait();
		});
	}

	this->mThread.start();
}

CaptureThread::~CaptureThread() {
	this->mThread.quit();
	this->mThread.wait();
	delete this->mWorker;
}

QImage CaptureThread::grabMonitor(HMONITOR monitor, int timeoutMs) {
	if (!this->mThread.isRunning()) return {};
	if (QThread::currentThread() == &this->mThread) return this->mWorker->grabMonitor(monitor, timeoutMs);

	struct Result {
		std::mutex mutex;
		std::condition_variable cv;
		bool done = false;
		QImage image;
	};
	auto result = std::make_shared<Result>();

	auto* worker = this->mWorker;
	QMetaObject::invokeMethod(
	    worker,
	    [worker, monitor, timeoutMs, result] {
		    auto image = worker->grabMonitor(monitor, timeoutMs);
		    std::lock_guard lock(result->mutex);
		    result->image = std::move(image);
		    result->done = true;
		    result->cv.notify_all();
	    },
	    Qt::QueuedConnection
	);

	std::unique_lock lock(result->mutex);
	result->cv.wait_for(
	    lock,
	    std::chrono::milliseconds(timeoutMs) + std::chrono::milliseconds(500),
	    [&] { return result->done; }
	);
	return result->done ? result->image : QImage();
}

} // namespace qs::windows::capture

#include "capture.moc"
