// Runs the production compute pass with a synthetic texture on D3D11 WARP.
// No WGC session, desktop pixels, physical monitor or HDR setting is needed.

#include <array>
#include <cstring>
#include <cwchar>

#include <qfloat16.h>
#include <qtest.h>

#include "capture_color.hpp"
#include "capture_format.hpp"

using namespace qs::windows::capture;

class CaptureColorTest: public QObject {
	Q_OBJECT;

private slots:
	void onlyOptedInStillMonitorUsesHdr();
	void whiteLevelFollowsDisplayConfigTarget();
	void shaderConvertsScRgb_data();
	void shaderConvertsScRgb();
};

void CaptureColorTest::onlyOptedInStillMonitorUsesHdr() {
	auto monitor = reinterpret_cast<HMONITOR>(quintptr(1));
	auto window = reinterpret_cast<HWND>(quintptr(2));
	QVERIFY(wantsHdrStill(true, false, nullptr, monitor));
	QVERIFY(!wantsHdrStill(false, false, nullptr, monitor));
	QVERIFY(!wantsHdrStill(true, true, nullptr, monitor));
	QVERIFY(!wantsHdrStill(true, false, window, monitor));
	QVERIFY(!wantsHdrStill(true, false, window, nullptr));
	QVERIFY(!wantsHdrStill(true, false, nullptr, nullptr));

	QVERIFY(isHdrOutput(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
	QVERIFY(!isHdrOutput(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
	QVERIFY(!isHdrOutput(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
	QCOMPARE(HDR_STILL_INPUT_FORMAT.dxgi, DXGI_FORMAT_R16G16B16A16_FLOAT);
	QCOMPARE(HDR_STILL_INPUT_FORMAT.image, QImage::Format_Invalid);
	QCOMPARE(HDR_STILL_OUTPUT_FORMAT.dxgi, DXGI_FORMAT_R8G8B8A8_UNORM);
}

void CaptureColorTest::whiteLevelFollowsDisplayConfigTarget() {
	std::array<DISPLAYCONFIG_PATH_INFO, 3> paths {};
	paths[0].sourceInfo.id = 1;
	paths[0].targetInfo.adapterId = {30, 4};
	paths[0].targetInfo.id = 10;
	paths[1].sourceInfo.id = 2;
	paths[1].targetInfo.adapterId = {60, 8};
	paths[1].targetInfo.id = 20;
	paths[2] = paths[1]; // A second output cloning DISPLAY2.
	paths[2].targetInfo.id = 21;

	bool whiteAvailable = true;
	int whiteQueries = 0;
	auto getInfo = [&](DISPLAYCONFIG_DEVICE_INFO_HEADER* header) -> LONG {
		if (header->type == DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME) {
			auto* source = reinterpret_cast<DISPLAYCONFIG_SOURCE_DEVICE_NAME*>(header);
			wcscpy_s(source->viewGdiDeviceName, header->id == 1 ? L"\\\\.\\DISPLAY1" : L"\\\\.\\DISPLAY2");
			return ERROR_SUCCESS;
		}
		++whiteQueries;
		if (!whiteAvailable || header->type != DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL)
			return ERROR_NOT_SUPPORTED;
		auto* white = reinterpret_cast<DISPLAYCONFIG_SDR_WHITE_LEVEL*>(header);
		if (header->id == 10 && header->adapterId.LowPart == 30 && header->adapterId.HighPart == 4)
			white->SDRWhiteLevel = 4000;
		else if (header->id == 20 && header->adapterId.LowPart == 60 && header->adapterId.HighPart == 8)
			white->SDRWhiteLevel = 2500;
		else return ERROR_INVALID_PARAMETER;
		return ERROR_SUCCESS;
	};

	auto distinct = std::span(paths).first(2);
	QCOMPARE(sdrWhiteScale(displaySdrWhiteLevel(L"\\\\.\\display1", distinct, getInfo)), 4.0F);
	QCOMPARE(sdrWhiteScale(displaySdrWhiteLevel(L"\\\\.\\DISPLAY2", distinct, getInfo)), 2.5F);
	QCOMPARE(sdrWhiteScale(displaySdrWhiteLevel(L"\\\\.\\DISPLAY2", paths, getInfo)), 1.0F);
	QCOMPARE(sdrWhiteScale(displaySdrWhiteLevel(L"\\\\.\\DISPLAY3", paths, getInfo)), 1.0F);
	QCOMPARE(whiteQueries, 2); // No metadata from an ambiguous or unrelated source.
	whiteAvailable = false;
	QCOMPARE(sdrWhiteScale(displaySdrWhiteLevel(L"\\\\.\\DISPLAY1", distinct, getInfo)), 1.0F);
	QCOMPARE(sdrWhiteScale(0), 1.0F);
}

void CaptureColorTest::shaderConvertsScRgb_data() {
	QTest::addColumn<float>("whiteScale");
	QTest::newRow("reference-white-fallback") << 1.0F;
	QTest::newRow("200-nit-SDR-white") << 2.5F;
	QTest::newRow("320-nit-SDR-white") << 4.0F;
}

void CaptureColorTest::shaderConvertsScRgb() {
	QFETCH(float, whiteScale);
	winrt::com_ptr<ID3D11Device> device;
	winrt::com_ptr<ID3D11DeviceContext> context;
	QCOMPARE(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
	                          D3D11_SDK_VERSION, device.put(), nullptr, context.put()), S_OK);

	constexpr UINT WIDTH = 9;
	constexpr UINT PITCH = WIDTH + 2;
	constexpr UINT HEIGHT = 2;
	using HalfPixel = std::array<qfloat16, 4>;
	static_assert(sizeof(HalfPixel) == 8);
	std::array<HalfPixel, PITCH * (HEIGHT + 1)> pixels {};
	auto pixel = [whiteScale](float r, float g, float b) -> HalfPixel {
		return {qfloat16(r * whiteScale), qfloat16(g * whiteScale), qfloat16(b * whiteScale), qfloat16(0)};
	};
	for (UINT y = 0; y < HEIGHT; ++y) {
		auto* row = pixels.data() + y * PITCH;
		row[0] = pixel(0, 0, 0);
		row[1] = pixel(0.18F, 0.18F, 0.18F);
		row[2] = pixel(0.5F, 0.5F, 0.5F);
		row[3] = pixel(1, 1, 1);
		row[4] = pixel(2, 2, 2);
		row[5] = pixel(4, 4, 4);
		row[6] = pixel(0.5F, 0.25F, 0.125F);
		row[7] = pixel(-0.5F, 0.5F, -0.1F);
		row[8] = pixel(0, 0, y == 0 ? 0.5F : 0.25F);
	}

	D3D11_TEXTURE2D_DESC desc {};
	desc.Width = PITCH;
	desc.Height = HEIGHT + 1;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = HDR_STILL_INPUT_FORMAT.dxgi;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	const D3D11_SUBRESOURCE_DATA init {pixels.data(), PITCH * sizeof(HalfPixel), 0};
	winrt::com_ptr<ID3D11Texture2D> source;
	QCOMPARE(device->CreateTexture2D(&desc, &init, source.put()), S_OK);

	desc.Width = WIDTH;
	desc.Height = HEIGHT;
	desc.Format = HDR_STILL_OUTPUT_FORMAT.dxgi;
	winrt::com_ptr<ID3D11Texture2D> dest;
	QCOMPARE(device->CreateTexture2D(&desc, nullptr, dest.put()), S_OK);

	HdrStillConverter converter;
	QCOMPARE(converter.initialize(device.get(), whiteScale), S_OK);
	QCOMPARE(converter.convert(device.get(), context.get(), source.get(), dest.get(), WIDTH, HEIGHT), S_OK);

	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	winrt::com_ptr<ID3D11Texture2D> staging;
	QCOMPARE(device->CreateTexture2D(&desc, nullptr, staging.put()), S_OK);
	context->CopyResource(staging.get(), dest.get());
	D3D11_MAPPED_SUBRESOURCE mapped {};
	QCOMPARE(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped), S_OK);
	std::array<std::array<quint8, WIDTH * 4>, HEIGHT> actual {};
	for (UINT y = 0; y < HEIGHT; ++y)
		std::memcpy(actual[y].data(), static_cast<const char*>(mapped.pData) + y * mapped.RowPitch, WIDTH * 4);
	context->Unmap(staging.get(), 0);

	for (UINT y = 0; y < HEIGHT; ++y) {
		const int expected[WIDTH][3] = {
		    {0, 0, 0}, {118, 118, 118}, {188, 188, 188}, {240, 240, 240},
		    {250, 250, 250}, {253, 253, 253}, {188, 137, 99}, {0, 188, 0},
		    {0, 0, y == 0 ? 188 : 137},
		};
		for (UINT x = 0; x < WIDTH; ++x) {
			for (UINT channel = 0; channel < 3; ++channel) {
				auto value = actual[y][4 * x + channel];
				auto target = expected[x][channel];
				auto message = QStringLiteral("row %1, pixel %2, channel %3: expected %4, got %5")
				                   .arg(y).arg(x).arg(channel).arg(target).arg(value);
				QVERIFY2(qAbs(value - target) <= 1, qPrintable(message));
			}
			QCOMPARE(actual[y][4 * x + 3], 255);
		}
	}
}

QTEST_GUILESS_MAIN(CaptureColorTest)
#include "capture_color_test.moc"
