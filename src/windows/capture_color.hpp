#pragma once

#include <optional>
#include <span>

#include <qt_windows.h>

#include <d3d11.h>
#include <dxgi1_6.h>
#include <winrt/base.h>

namespace qs::windows::capture {

// DXGI describes the output signal, not the encoding of the WGC texture.
// Windows reports a desktop in HDR mode as HDR10 here; FP16 WGC is scRGB.
constexpr bool isHdrOutput(DXGI_COLOR_SPACE_TYPE colorSpace) {
	return colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
}

constexpr bool wantsHdrStill(bool optIn, bool live, HWND window, HMONITOR monitor) {
	return optIn && !live && window == nullptr && monitor != nullptr;
}

// DisplayConfig reports SDR white as a multiple of 80 nits, in thousandths.
// If unavailable, use scRGB reference white, never another screen's setting.
constexpr float sdrWhiteScale(std::optional<UINT32> level) {
	return level && *level >= 1000 ? static_cast<float>(*level) / 1000.0F : 1.0F;
}

template <typename GetDeviceInfo>
std::optional<UINT32> displaySdrWhiteLevel(
    const wchar_t* gdiDevice,
    std::span<const DISPLAYCONFIG_PATH_INFO> paths,
    GetDeviceInfo getDeviceInfo
) {
	const DISPLAYCONFIG_PATH_TARGET_INFO* target = nullptr;
	for (const auto& path: paths) {
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source {};
		source.header = {
		    DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
		    sizeof(source),
		    path.sourceInfo.adapterId,
		    path.sourceInfo.id
		};
		if (getDeviceInfo(&source.header) != ERROR_SUCCESS) return std::nullopt;
		if (CompareStringOrdinal(source.viewGdiDeviceName, -1, gdiDevice, -1, TRUE) != CSTR_EQUAL)
			continue;
		// A cloned GDI source does not identify one physical white level.
		if (target != nullptr) return std::nullopt;
		target = &path.targetInfo;
	}
	if (target == nullptr) return std::nullopt;

	DISPLAYCONFIG_SDR_WHITE_LEVEL white {};
	white.header = {
	    DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL,
	    sizeof(white),
	    target->adapterId,
	    target->id
	};
	if (getDeviceInfo(&white.header) != ERROR_SUCCESS) return std::nullopt;
	return white.SDRWhiteLevel;
}

struct HdrMonitorColor {
	float whiteScale;
	bool hasWhiteLevel;
};

[[nodiscard]] std::optional<HdrMonitorColor> hdrMonitorColor(HMONITOR monitor);

// Capture-only compute pass. The result is opaque, sRGB-encoded
// R8G8B8A8_UNORM, not an SRGB view (the scene graph expects encoded bytes).
class HdrStillConverter {
public:
	HRESULT initialize(ID3D11Device* device, float whiteScale);

	// Crop to the WGC content size, which can be smaller than the pool texture.
	// The caller holds the producer's keyed mutex for dest.
	HRESULT convert(
	    ID3D11Device* device,
	    ID3D11DeviceContext* context,
	    ID3D11Texture2D* source,
	    ID3D11Texture2D* dest,
	    UINT width,
	    UINT height
	) const;

private:
	winrt::com_ptr<ID3D11ComputeShader> shader;
	winrt::com_ptr<ID3D11Buffer> settings;
};

} // namespace qs::windows::capture
