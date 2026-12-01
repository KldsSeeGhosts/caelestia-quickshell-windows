#include "capture_color.hpp"
#include "capture_format.hpp"

#include <memory>
#include <type_traits>
#include <vector>

#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <qlogging.h>
#include <qloggingcategory.h>

namespace qs::windows::capture {

namespace {

Q_LOGGING_CATEGORY(logCaptureColor, "quickshell.windows.capture", QtWarningMsg);

constexpr UINT GROUP_SIZE = 8;

constexpr char TONE_MAP[] = R"(
Texture2D<float4> inputFrame : register(t0);
RWTexture2D<unorm float4> outputFrame : register(u0);
cbuffer MonitorColor : register(b0) { float whiteScale; };

float toSrgb(float value) {
    return value <= 0.0031308 ? 12.92 * value : 1.055 * pow(value, 1.0 / 2.4) - 0.055;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint width, height;
    outputFrame.GetDimensions(width, height);
    if (id.x >= width || id.y >= height) return;

    // scRGB uses linear Rec.709 primaries; 1.0 is 80 nits. Negative
    // components are outside the SDR gamut and cannot be encoded in this PNG.
    float3 rgb = clamp(inputFrame.Load(int3(id.xy, 0)).rgb, 0.0, 65504.0) / whiteScale;
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    // Keep midtones unchanged. A continuous shoulder with unit slope at
    // the knee reserves output codes above diffuse white for HDR highlights.
    // Scale all channels together to avoid clipping one channel at a time.
    if (peak > 0.75) {
        float mapped = 1.0 - 0.25 / (1.0 + (peak - 0.75) / 0.25);
        rgb *= mapped / peak;
    }
    outputFrame[id.xy] = float4(toSrgb(rgb.r), toSrgb(rgb.g), toSrgb(rgb.b), 1.0);
}
)";

bool monitorInHdrMode(HMONITOR monitor) {
	winrt::com_ptr<IDXGIFactory1> factory;
	if (monitor == nullptr || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) return false;

	// A secondary monitor need not belong to the capture device's adapter.
	for (UINT index = 0;; ++index) {
		winrt::com_ptr<IDXGIAdapter1> adapter;
		if (FAILED(factory->EnumAdapters1(index, adapter.put()))) break;
		for (UINT outputIndex = 0;; ++outputIndex) {
			winrt::com_ptr<IDXGIOutput> output;
			if (FAILED(adapter->EnumOutputs(outputIndex, output.put()))) break;
			auto output6 = output.try_as<IDXGIOutput6>();
			DXGI_OUTPUT_DESC1 desc {};
			if (output6 && SUCCEEDED(output6->GetDesc1(&desc)) && desc.AttachedToDesktop
			    && desc.Monitor == monitor)
				return isHdrOutput(desc.ColorSpace);
		}
	}
	return false;
}

std::optional<UINT32> querySdrWhiteLevel(HMONITOR monitor) {
	MONITORINFOEXW info {};
	info.cbSize = sizeof(info);
	if (!GetMonitorInfoW(monitor, &info)) return std::nullopt;

	for (int attempt = 0; attempt != 3; ++attempt) {
		UINT32 pathCount = 0;
		UINT32 modeCount = 0;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS
		    || pathCount == 0)
			break;
		std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
		std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
		auto result = QueryDisplayConfig(
		    QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr
		);
		if (result == ERROR_INSUFFICIENT_BUFFER) continue;
		if (result != ERROR_SUCCESS) break;
		return displaySdrWhiteLevel(
		    info.szDevice, std::span(paths).first(pathCount), DisplayConfigGetDeviceInfo
		);
	}
	return std::nullopt;
}

} // namespace

std::optional<HdrMonitorColor> hdrMonitorColor(HMONITOR monitor) {
	if (!monitorInHdrMode(monitor)) return std::nullopt;
	const auto level = querySdrWhiteLevel(monitor);
	return HdrMonitorColor {sdrWhiteScale(level), level && *level >= 1000};
}

HRESULT HdrStillConverter::initialize(ID3D11Device* device, float whiteScale) {
	// The compiler is inbox on supported Windows releases. If it is missing,
	// report an HRESULT so the capture session can fall back to SDR.
	const std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> compiler(
	    LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), &FreeLibrary
	);
	if (!compiler) return HRESULT_FROM_WIN32(GetLastError());
	const auto compile = reinterpret_cast<decltype(&D3DCompile)>(
	    GetProcAddress(compiler.get(), "D3DCompile")
	);
	if (!compile) return HRESULT_FROM_WIN32(GetLastError());

	winrt::com_ptr<ID3DBlob> bytecode;
	winrt::com_ptr<ID3DBlob> diagnostics;
	auto hr = compile(
	    TONE_MAP, sizeof(TONE_MAP) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0,
	    bytecode.put(), diagnostics.put()
	);
	if (FAILED(hr)) {
		if (diagnostics)
			qCWarning(logCaptureColor) << "HDR still shader compile failed:"
			                           << static_cast<const char*>(diagnostics->GetBufferPointer());
		return hr;
	}
	hr = device->CreateComputeShader(
	    bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, this->shader.put()
	);
	if (FAILED(hr)) return hr;

	const float constants[4] = {whiteScale};
	D3D11_BUFFER_DESC desc {};
	desc.ByteWidth = sizeof(constants);
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	const D3D11_SUBRESOURCE_DATA data {constants, 0, 0};
	return device->CreateBuffer(&desc, &data, this->settings.put());
}

HRESULT HdrStillConverter::convert(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    ID3D11Texture2D* source,
    ID3D11Texture2D* dest,
    UINT width,
    UINT height
) const {
	D3D11_TEXTURE2D_DESC sourceDesc {};
	source->GetDesc(&sourceDesc);
	if (sourceDesc.Format != HDR_STILL_INPUT_FORMAT.dxgi || width == 0 || height == 0
	    || width > sourceDesc.Width || height > sourceDesc.Height)
		return E_INVALIDARG;
	D3D11_TEXTURE2D_DESC destDesc {};
	dest->GetDesc(&destDesc);
	if (destDesc.Format != HDR_STILL_OUTPUT_FORMAT.dxgi || destDesc.Width != width
	    || destDesc.Height != height)
		return E_INVALIDARG;

	// WGC does not promise shader-resource bind flags on the pool texture.
	D3D11_TEXTURE2D_DESC desc {};
	desc.Width = width;
	desc.Height = height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = sourceDesc.Format;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	winrt::com_ptr<ID3D11Texture2D> input;
	auto hr = device->CreateTexture2D(&desc, nullptr, input.put());
	if (FAILED(hr)) return hr;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	hr = device->CreateShaderResourceView(input.get(), nullptr, srv.put());
	if (FAILED(hr)) return hr;

	desc.Format = HDR_STILL_OUTPUT_FORMAT.dxgi;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	winrt::com_ptr<ID3D11Texture2D> output;
	hr = device->CreateTexture2D(&desc, nullptr, output.put());
	if (FAILED(hr)) return hr;
	winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	hr = device->CreateUnorderedAccessView(output.get(), nullptr, uav.put());
	if (FAILED(hr)) return hr;

	// This context is shared by WGC callbacks. Keep the compute state and
	// dispatch together; no graphics state is changed.
	winrt::com_ptr<ID3D11Multithread> lock;
	hr = context->QueryInterface(IID_PPV_ARGS(lock.put()));
	if (FAILED(hr)) return hr;
	lock->Enter();
	const D3D11_BOX box {0, 0, 0, width, height, 1};
	context->CopySubresourceRegion(input.get(), 0, 0, 0, 0, source, 0, &box);
	context->CSSetShader(this->shader.get(), nullptr, 0);
	auto* inputView = srv.get();
	auto* outputView = uav.get();
	auto* constants = this->settings.get();
	context->CSSetShaderResources(0, 1, &inputView);
	context->CSSetUnorderedAccessViews(0, 1, &outputView, nullptr);
	context->CSSetConstantBuffers(0, 1, &constants);
	context->Dispatch((width + GROUP_SIZE - 1) / GROUP_SIZE, (height + GROUP_SIZE - 1) / GROUP_SIZE, 1);
	inputView = nullptr;
	outputView = nullptr;
	constants = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &outputView, nullptr);
	context->CSSetShaderResources(0, 1, &inputView);
	context->CSSetConstantBuffers(0, 1, &constants);
	context->CSSetShader(nullptr, nullptr, 0);
	context->CopyResource(dest, output.get());
	lock->Leave();
	return device->GetDeviceRemovedReason();
}

} // namespace qs::windows::capture
