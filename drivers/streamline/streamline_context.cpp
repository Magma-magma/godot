/**************************************************************************/
/*  streamline_context.cpp                                                */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "streamline_context.h"

#ifdef STREAMLINE_ENABLED
#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#endif

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnon-virtual-dtor"
#pragma clang diagnostic ignored "-Wshadow"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

#if STREAMLINE_ENABLED_VULKAN
#include <vulkan/vulkan.h>
#endif

#if STREAMLINE_ENABLED_D3D12
#include <d3d12.h>
#endif

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/os/os.h"

StreamlineContext &StreamlineContext::get() {
	static StreamlineContext _context;
	return _context;
}

#ifdef _WIN32
static bool verify_streamline_signature(const wchar_t *p_path, HANDLE p_file) {
	WINTRUST_FILE_INFO file = {};
	file.cbStruct = sizeof(file);
	file.pcwszFilePath = p_path;
	file.hFile = p_file;
	GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
	// The SDK also carries a secondary signature under a private NVIDIA root.
	// Bind the publisher check to the primary signature verified by Windows.
	WINTRUST_SIGNATURE_SETTINGS signature = {};
	signature.cbStruct = sizeof(signature);
	signature.dwFlags = WSS_VERIFY_SPECIFIC;
	signature.dwIndex = 0;
	WINTRUST_DATA trust = {};
	trust.cbStruct = sizeof(trust);
	trust.dwUIChoice = WTD_UI_NONE;
	trust.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
	trust.dwUnionChoice = WTD_CHOICE_FILE;
	trust.pFile = &file;
	trust.dwStateAction = WTD_STATEACTION_VERIFY;
	trust.pSignatureSettings = &signature;
	bool valid = false;
	if (WinVerifyTrust(nullptr, &policy, &trust) == ERROR_SUCCESS && signature.dwVerifiedSigIndex == 0) {
		CRYPT_PROVIDER_DATA *data = WTHelperProvDataFromStateData(trust.hWVTStateData);
		CRYPT_PROVIDER_SGNR *signer = data ? WTHelperGetProvSignerFromChain(data, 0, FALSE, 0) : nullptr;
		CRYPT_PROVIDER_CERT *leaf = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
		if (leaf && leaf->pCert && leaf->pCert->pCertInfo) {
			// SHA-256 of the NVIDIA signing public key in Streamline 2.14.16 bin/x64/sl.interposer.dll.
			const CRYPT_BIT_BLOB &key = leaf->pCert->pCertInfo->SubjectPublicKeyInfo.PublicKey;
			uint8_t digest[32];
			valid = key.pbData && key.cbData && CryptoCore::sha256(key.pbData, key.cbData, digest) == OK &&
					String::hex_encode_buffer(digest, sizeof(digest)) == "d77de37df4eb62b8ba6ab7cb8bafb9b8209fd755cb26a864dca9f608904c702c";
		}
	}
	trust.dwStateAction = WTD_STATEACTION_CLOSE;
	WinVerifyTrust(nullptr, &policy, &trust);
	return valid;
}
#endif

void StreamlineContext::shutdown(bool p_unload_interposer) {
	MutexLock lock(mutex);
	if (slShutdown) {
		slShutdown();
	}
	// Vulkan dispatch pointers can still refer to the interposer during device teardown.
	void *module = interposer;
	*this = StreamlineContext();
	if (module && p_unload_interposer) {
		FreeLibrary(static_cast<HMODULE>(module));
	} else {
		interposer = module;
	}
}

void StreamlineContext::load_functions(bool d3d12) {
#ifdef _WIN32
	const String path = OS::get_singleton()->get_executable_path().get_base_dir().path_join("sl.interposer.dll").replace_char('/', '\\');
	const Char16String path_utf16 = path.utf16();
	const wchar_t *filename = reinterpret_cast<const wchar_t *>(path_utf16.get_data());
	HANDLE file = CreateFileW(filename, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		const DWORD error = GetLastError();
		if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
			WARN_PRINT(vformat("Cannot open '%s' (Windows error %d). Disabling Streamline.", path, error));
		}
		return;
	}
	// Keep the verified file open without write or delete sharing until the loader maps it.
	if (!verify_streamline_signature(filename, file)) {
		CloseHandle(file);
		WARN_PRINT(vformat("Signature verification failed for '%s'. Disabling Streamline.", path));
		return;
	}
	HMODULE streamline = LoadLibraryExW(filename, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
	const DWORD load_error = streamline == nullptr ? GetLastError() : ERROR_SUCCESS;
	CloseHandle(file);
	if (streamline == nullptr) {
		WARN_PRINT(vformat("LoadLibraryExW failed for '%s' (Windows error %d). Disabling Streamline.", path, load_error));
		return;
	}
#define SL_GETPROC(type, name) (type *)(void *)GetProcAddress(streamline, name)
	this->slInit = SL_GETPROC(PFun_slInit, "slInit");
	this->slShutdown = SL_GETPROC(PFun_slShutdown, "slShutdown");
	this->slIsFeatureSupported = SL_GETPROC(PFun_slIsFeatureSupported, "slIsFeatureSupported");
	this->slGetFeatureFunction = SL_GETPROC(PFun_slGetFeatureFunction, "slGetFeatureFunction");
	this->slGetNewFrameToken = SL_GETPROC(PFun_slGetNewFrameToken, "slGetNewFrameToken");
	this->slSetFeatureLoaded = SL_GETPROC(PFun_slSetFeatureLoaded, "slSetFeatureLoaded");
	this->slSetD3DDevice = SL_GETPROC(PFun_slSetD3DDevice, "slSetD3DDevice");

	this->slAllocateResources = SL_GETPROC(PFun_slAllocateResources, "slAllocateResources");
	this->slFreeResources = SL_GETPROC(PFun_slFreeResources, "slFreeResources");
	this->slEvaluateFeature = SL_GETPROC(PFun_slEvaluateFeature, "slEvaluateFeature");
	this->slSetTagForFrame = SL_GETPROC(PFun_slSetTagForFrame, "slSetTagForFrame");
	this->slSetConstants = SL_GETPROC(PFun_slSetConstants, "slSetConstants");
#undef SL_GETPROC
	if (!slInit || !slShutdown || !slGetFeatureFunction || !slIsFeatureSupported) {
		*this = StreamlineContext();
		FreeLibrary(streamline);
		ERR_FAIL_MSG("Streamline is missing required entry points.");
	}
	interposer = streamline;

#if STREAMLINE_ENABLED_D3D12
	if (d3d12) {
		this->func_CreateDXGIFactory = (void *)GetProcAddress(streamline, "CreateDXGIFactory");
		this->func_CreateDXGIFactory1 = (void *)GetProcAddress(streamline, "CreateDXGIFactory1");
		this->func_CreateDXGIFactory2 = (void *)GetProcAddress(streamline, "CreateDXGIFactory2");
		this->func_D3D12CreateDevice = (void *)GetProcAddress(streamline, "D3D12CreateDevice");
		this->func_D3D12GetInterface = (void *)GetProcAddress(streamline, "D3D12GetInterface");
		this->func_DXGIGetDebugInterface1 = (void *)GetProcAddress(streamline, "DXGIGetDebugInterface1");
	}
#endif
#endif
}

void StreamlineContext::load_functions_post_init() {
	if (slGetFeatureFunction) {
		slGetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", (void *&)this->slReflexSetOptions);
		slGetFeatureFunction(sl::kFeatureReflex, "slReflexSleep", (void *&)this->slReflexSleep);
		slGetFeatureFunction(sl::kFeatureReflex, "slReflexGetState", (void *&)this->slReflexGetState);
		slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", (void *&)this->slPCLSetMarker);
		slGetFeatureFunction(sl::kFeaturePCL, "slPCLSetOptions", (void *&)this->slPCLSetOptions);
		slGetFeatureFunction(sl::kFeaturePCL, "slPCLGetState", (void *&)this->slPCLGetState);

		slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", (void *&)this->slDLSSGetOptimalSettings);
		slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetState", (void *&)this->slDLSSGetState);
		slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", (void *&)this->slDLSSSetOptions);

		slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", (void *&)this->slDLSSGGetState);
		slGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", (void *&)this->slDLSSGSetOptions);

		// DLSS Ray Reconstruction (DLSS-RR)
		slGetFeatureFunction(sl::kFeatureDLSS_RR, "slDLSSDGetOptimalSettings", (void *&)this->slDLSSDGetOptimalSettings);
		slGetFeatureFunction(sl::kFeatureDLSS_RR, "slDLSSDGetState", (void *&)this->slDLSSDGetState);
		slGetFeatureFunction(sl::kFeatureDLSS_RR, "slDLSSDSetOptions", (void *&)this->slDLSSDSetOptions);

		slGetFeatureFunction(sl::kFeatureNIS, "slNISSetOptions", (void *&)this->slNISSetOptions);
	}
	const bool can_evaluate = slSetConstants && slSetTagForFrame && slEvaluateFeature && slGetNewFrameToken && slFreeResources;
	auto &caps = streamline_capabilities;
	caps.dlss_available = caps.dlss_available && can_evaluate && slDLSSGetOptimalSettings && slDLSSSetOptions;
	caps.dlss_rr_available = caps.dlss_rr_available && can_evaluate && slDLSSDGetOptimalSettings && slDLSSDSetOptions;
	caps.reflex_available = caps.reflex_available && slGetNewFrameToken && slReflexSetOptions && slReflexGetState && slReflexSleep;
	caps.pcl_available = caps.pcl_available && slGetNewFrameToken && slPCLSetMarker && slPCLGetState && slPCLSetOptions;
	caps.dlss_g_available = caps.dlss_g_available && caps.reflex_available && caps.pcl_available && slDLSSGSetOptions && slDLSSGGetState && slFreeResources;
	caps.nis_available = caps.nis_available && can_evaluate && slNISSetOptions;
	pcl_options_dirty = caps.pcl_available;
	reflex_options_dirty = caps.reflex_available;
}

static void _enumerate_support(StreamlineContext *self, sl::AdapterInfo &adapterInfo, StreamlineCapabilities &outSupport) {
	if (self->slIsFeatureSupported) {
		outSupport.dlss_available = self->slIsFeatureSupported(sl::kFeatureDLSS, adapterInfo) == sl::Result::eOk;
		outSupport.dlss_g_available = self->slIsFeatureSupported(sl::kFeatureDLSS_G, adapterInfo) == sl::Result::eOk;
		outSupport.dlss_rr_available = self->slIsFeatureSupported(sl::kFeatureDLSS_RR, adapterInfo) == sl::Result::eOk;
		outSupport.reflex_available = self->slIsFeatureSupported(sl::kFeatureReflex, adapterInfo) == sl::Result::eOk;
		outSupport.pcl_available = self->slIsFeatureSupported(sl::kFeaturePCL, adapterInfo) == sl::Result::eOk;
		outSupport.nis_available = self->slIsFeatureSupported(sl::kFeatureNIS, adapterInfo) == sl::Result::eOk;
	}
}

#if STREAMLINE_ENABLED_VULKAN
StreamlineCapabilities StreamlineContext::enumerate_support_vulkan(void *vk_physical_device) {
	VkPhysicalDevice device = (VkPhysicalDevice)vk_physical_device;
	StreamlineCapabilities support;
	sl::AdapterInfo adapterInfo;
	adapterInfo.vkPhysicalDevice = device;
	_enumerate_support(this, adapterInfo, support);
	return support;
}
#endif

#if STREAMLINE_ENABLED_D3D12
StreamlineCapabilities StreamlineContext::enumerate_support_d3d12(void *d3d_adapter_luid) {
	StreamlineCapabilities support;
	sl::AdapterInfo adapterInfo;
	adapterInfo.deviceLUID = (uint8_t *)d3d_adapter_luid;
	adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);
	_enumerate_support(this, adapterInfo, support);
	return support;
}

void StreamlineContext::init_device_d3d12(void *d3d12_device) {
	if (this->slSetD3DDevice) {
		sl::Result result = this->slSetD3DDevice(d3d12_device);
		ERR_FAIL_COND_MSG(result != sl::Result::eOk, StreamlineContext::result_to_string(result));
	}
}
#endif

#define STREAMLINE_GAME_ONLY \
	if (!is_game) \
		return;

Error StreamlineContext::dlss_clamp_render_size(int p_target_width, int p_target_height, int &r_render_width, int &r_render_height) {
	MutexLock lock(mutex);
	if (slDLSSGetOptimalSettings == nullptr || !streamline_capabilities.dlss_available) {
		return ERR_UNAVAILABLE;
	}

	// Ordered from the highest render resolution to the lowest.
	const sl::DLSSMode modes[] = { sl::DLSSMode::eDLAA, sl::DLSSMode::eUltraQuality, sl::DLSSMode::eMaxQuality, sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxPerformance, sl::DLSSMode::eUltraPerformance };
	constexpr int mode_count = sizeof(modes) / sizeof(modes[0]);

	sl::DLSSOptimalSettings settings[mode_count] = {};
	bool valid[mode_count] = {};

	for (int i = 0; i < mode_count; i++) {
		sl::DLSSOptions options = {};
		options.outputWidth = p_target_width;
		options.outputHeight = p_target_height;
		options.mode = modes[i];
		const auto &s = settings[i];
		valid[i] = slDLSSGetOptimalSettings(options, settings[i]) == sl::Result::eOk &&
				s.renderWidthMin > 0 && s.renderHeightMin > 0 &&
				s.optimalRenderWidth >= s.renderWidthMin && s.optimalRenderWidth <= MIN(s.renderWidthMax, uint32_t(p_target_width)) &&
				s.optimalRenderHeight >= s.renderHeightMin && s.optimalRenderHeight <= MIN(s.renderHeightMax, uint32_t(p_target_height));

		if (valid[i] &&
				r_render_width >= (int)settings[i].renderWidthMin && r_render_width <= (int)settings[i].renderWidthMax &&
				r_render_height >= (int)settings[i].renderHeightMin && r_render_height <= (int)settings[i].renderHeightMax) {
			return OK;
		}
	}

	// The requested size falls in a gap between two modes, or below the lowest one. Round down to
	// the exact size of the nearest mode that does not render more pixels than were asked for, so
	// lowering the resolution scale never makes the frame more expensive.
	int chosen = -1;
	for (int i = 0; i < mode_count; i++) {
		if (valid[i] && (int)settings[i].optimalRenderWidth <= r_render_width && (int)settings[i].optimalRenderHeight <= r_render_height) {
			chosen = i;
			break;
		}
	}

	if (chosen == -1) {
		// Below even Ultra Performance: use the lowest mode that is available.
		for (int i = mode_count - 1; i >= 0; i--) {
			if (valid[i]) {
				chosen = i;
				break;
			}
		}
	}

	if (chosen == -1) {
		return ERR_UNAVAILABLE;
	}

	r_render_width = (int)settings[chosen].optimalRenderWidth;
	r_render_height = (int)settings[chosen].optimalRenderHeight;
	return OK;
}

void StreamlineContext::dlssg_release(sl::ViewportHandle p_viewport) {
	if (dlssg_requested_viewport == p_viewport || dlssg_viewport == p_viewport) {
		dlssg_disable();
	}
}

void StreamlineContext::dlssg_update(sl::ViewportHandle p_viewport, bool p_enabled) {
	if (!is_game || !streamline_capabilities.dlss_g_available || !slDLSSGSetOptions) {
		return;
	}
	if (!p_enabled) {
		dlssg_release(p_viewport);
		return;
	}
	if (!streamline_capabilities.reflex_available || !streamline_capabilities.pcl_available) {
		WARN_PRINT_ONCE("DLSS Frame Generation requires Reflex and PCL.");
		return;
	}
	if (uint32_t(dlssg_requested_viewport) != UINT_MAX && dlssg_requested_viewport != p_viewport) {
		return;
	}
	// Reflex starts on the main thread. Keep the requesting viewport until activation or teardown.
	dlssg_requested_viewport = p_viewport;
	reflex_set_required_by_dlssg(true);
	if (dlssg_delay > 0 || !reflex_is_running()) {
		return;
	}
	if (!dlssg_active()) {
		sl::DLSSGOptions options{};
		options.mode = sl::DLSSGMode::eOn;
		options.numFramesToGenerate = 1;
		sl::Result result = slDLSSGSetOptions(p_viewport, options);
		if (result != sl::Result::eOk) {
			dlssg_disable();
			ERR_FAIL_MSG(result_to_string(result));
		}
		dlssg_viewport = p_viewport;
	}
	dlssg_report_status(p_viewport);
}

void StreamlineContext::dlssg_disable() {
	STREAMLINE_GAME_ONLY; // Disable DLSS-G for editor or project settings.

	if (slDLSSGSetOptions && (uint32_t)dlssg_viewport != UINT_MAX) {
		sl::DLSSGOptions dlssGOptions{};
		dlssGOptions.mode = sl::DLSSGMode::eOff;
		sl::Result result = slDLSSGSetOptions(dlssg_viewport, dlssGOptions);
		if (result != sl::Result::eOk) {
			ERR_PRINT(result_to_string(result));
		}

		dlssg_viewport = sl::ViewportHandle(-1);
	}
	dlssg_delay = 10;
	dlssg_last_status = 0;
	dlssg_requested_viewport = sl::ViewportHandle(-1);
	reflex_set_required_by_dlssg(false);
}

void StreamlineContext::reflex_set_options(const sl::ReflexOptions &opts) {
	STREAMLINE_GAME_ONLY; // Disable reflex for editor or project settings.

	reflex_options = opts;
	sl::Result result = this->slReflexSetOptions ? this->slReflexSetOptions(opts) : sl::Result::eOk;
	reflex_options_dirty = result != sl::Result::eOk;
	ERR_FAIL_COND_MSG(result != sl::Result::eOk, StreamlineContext::result_to_string(result));
}

// Recomputes the Reflex mode that is actually applied. DLSS-G only works while Reflex is
// running, so frame generation promotes an "off" request to low latency instead.
static sl::ReflexMode _effective_reflex_mode(sl::ReflexMode p_requested, bool p_required_by_dlssg) {
	if (p_required_by_dlssg && p_requested == sl::ReflexMode::eOff) {
		return sl::ReflexMode::eLowLatency;
	}
	return p_requested;
}

void StreamlineContext::reflex_request_mode(sl::ReflexMode p_mode) {
	reflex_requested_mode = p_mode;

	sl::ReflexMode effective = _effective_reflex_mode(reflex_requested_mode, reflex_required_by_dlssg);
	if (reflex_options.mode != effective) {
		reflex_options.mode = effective;
		reflex_options_dirty = true;
	}
}

void StreamlineContext::reflex_set_required_by_dlssg(bool p_required) {
	if (reflex_required_by_dlssg == p_required) {
		return;
	}
	reflex_required_by_dlssg = p_required;

	sl::ReflexMode effective = _effective_reflex_mode(reflex_requested_mode, reflex_required_by_dlssg);
	if (reflex_options.mode != effective) {
		if (p_required) {
			print_verbose("Streamline: enabling Reflex low latency mode, required by DLSS Frame Generation.");
		}
		reflex_options.mode = effective;
		// The options are applied on the main thread in STREAMLINE_MARKER_BEFORE_MESSAGE_LOOP,
		// since this can be called from the rendering thread.
		reflex_options_dirty = true;
	}
}

void StreamlineContext::dlssg_report_status(const sl::ViewportHandle &p_viewport) {
	if (slDLSSGGetState == nullptr) {
		return;
	}

	sl::DLSSGState state{};
	if (slDLSSGGetState(p_viewport, state, nullptr) != sl::Result::eOk) {
		return;
	}

	uint32_t status = (uint32_t)state.status;
	if (status == dlssg_last_status) {
		return; // Only report changes, this is polled every frame.
	}
	dlssg_last_status = status;

	if (status == (uint32_t)sl::DLSSGStatus::eOk) {
		return;
	}

	// DLSS-G presents magenta frames when any of these are set, so make the reason visible.
	String reasons;
	if (status & (uint32_t)sl::DLSSGStatus::eFailResolutionTooLow) {
		reasons += "\n- Output resolution is too low (minimum " + itos(state.minWidthOrHeight) + " px).";
	}
	if (status & (uint32_t)sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime) {
		reasons += "\n- Reflex is not running. Reflex must be active while DLSS Frame Generation is on.";
	}
	if (status & (uint32_t)sl::DLSSGStatus::eFailHDRFormatNotSupported) {
		reasons += "\n- The swap chain back buffer format is not supported.";
	}
	if (status & (uint32_t)sl::DLSSGStatus::eFailCommonConstantsInvalid) {
		reasons += "\n- Invalid common constants were provided (camera matrices, jitter or motion vectors).";
	}
	if (status & (uint32_t)sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled) {
		reasons += "\n- IDXGISwapChain3::GetCurrentBackBufferIndex was not called before presenting.";
	}
	if (reasons.is_empty()) {
		reasons = "\n- Unknown status: " + itos(status) + ".";
	}

	ERR_PRINT("DLSS Frame Generation is not working and will present corrupted (magenta) frames:" + reasons);
}

void StreamlineContext::pcl_set_options(const sl::PCLOptions &opts) {
	STREAMLINE_GAME_ONLY; // Disable PCL for editor or project settings.

	pcl_options = opts;
	pcl_options_dirty = false;
	sl::Result result = this->slPCLSetOptions ? this->slPCLSetOptions(opts) : sl::Result::eOk;
	sl::PCLState state{};
	latency_message = result == sl::Result::eOk && slPCLGetState && slPCLGetState(state) == sl::Result::eOk ? state.statsWindowMessage : 0;
	ERR_FAIL_COND_MSG(result != sl::Result::eOk, StreamlineContext::result_to_string(result));
}

void StreamlineContext::pcl_marker(sl::FrameToken *frameToken, sl::PCLMarker marker) {
	STREAMLINE_GAME_ONLY; // Disable PCL for editor or project settings.

	sl::Result result = this->slPCLSetMarker ? this->slPCLSetMarker(marker, *frameToken) : sl::Result::eOk;
	ERR_FAIL_COND_MSG(result != sl::Result::eOk, StreamlineContext::result_to_string(result));
}

void StreamlineContext::reflex_sleep(sl::FrameToken *frameToken) {
	STREAMLINE_GAME_ONLY; // Disable reflex for editor or project settings.

	if (frameToken == nullptr) {
		return;
	}

	sl::Result result = this->slReflexSleep ? this->slReflexSleep(*frameToken) : sl::Result::eOk;
	ERR_FAIL_COND_MSG(result != sl::Result::eOk, StreamlineContext::result_to_string(result));
}

void StreamlineContext::reflex_get_state(sl::ReflexState &reflexState) {
	STREAMLINE_GAME_ONLY; // Disable reflex for editor or project settings.

	sl::Result result = this->slReflexGetState ? this->slReflexGetState(reflexState) : sl::Result::eOk;
	ERR_FAIL_COND_MSG(result != sl::Result::eOk, StreamlineContext::result_to_string(result));
}

sl::FrameToken *StreamlineContext::get_new_frame_token() {
	last_token = nullptr;
	sl::Result result = this->slGetNewFrameToken ? this->slGetNewFrameToken(last_token, nullptr) : sl::Result::eOk;
	ERR_FAIL_COND_V_MSG(result != sl::Result::eOk, nullptr, StreamlineContext::result_to_string(result));
	return last_token;
}

const char *StreamlineContext::result_to_string(sl::Result result) {
	switch (result) {
		case sl::Result::eOk:
			return "sl::eOk";
		case sl::Result::eErrorIO:
			return "sl::eErrorIO";
		case sl::Result::eErrorDriverOutOfDate:
			return "sl::eErrorDriverOutOfDate";
		case sl::Result::eErrorOSOutOfDate:
			return "sl::eErrorOSOutOfDate";
		case sl::Result::eErrorOSDisabledHWS:
			return "sl::eErrorOSDisabledHWS";
		case sl::Result::eErrorDeviceNotCreated:
			return "sl::eErrorDeviceNotCreated";
		case sl::Result::eErrorNoSupportedAdapterFound:
			return "sl::eErrorNoSupportedAdapterFound";
		case sl::Result::eErrorAdapterNotSupported:
			return "sl::eErrorAdapterNotSupported";
		case sl::Result::eErrorNoPlugins:
			return "sl::eErrorNoPlugins";
		case sl::Result::eErrorVulkanAPI:
			return "sl::eErrorVulkanAPI";
		case sl::Result::eErrorDXGIAPI:
			return "sl::eErrorDXGIAPI";
		case sl::Result::eErrorD3DAPI:
			return "sl::eErrorD3DAPI";
		case sl::Result::eErrorNRDAPI:
			return "sl::eErrorNRDAPI";
		case sl::Result::eErrorNVAPI:
			return "sl::eErrorNVAPI";
		case sl::Result::eErrorReflexAPI:
			return "sl::eErrorReflexAPI";
		case sl::Result::eErrorNGXFailed:
			return "sl::eErrorNGXFailed";
		case sl::Result::eErrorJSONParsing:
			return "sl::eErrorJSONParsing";
		case sl::Result::eErrorMissingProxy:
			return "sl::eErrorMissingProxy";
		case sl::Result::eErrorMissingResourceState:
			return "sl::eErrorMissingResourceState";
		case sl::Result::eErrorInvalidIntegration:
			return "sl::eErrorInvalidIntegration";
		case sl::Result::eErrorMissingInputParameter:
			return "sl::eErrorMissingInputParameter";
		case sl::Result::eErrorNotInitialized:
			return "sl::eErrorNotInitialized";
		case sl::Result::eErrorComputeFailed:
			return "sl::eErrorComputeFailed";
		case sl::Result::eErrorInitNotCalled:
			return "sl::eErrorInitNotCalled";
		case sl::Result::eErrorExceptionHandler:
			return "sl::eErrorExceptionHandler";
		case sl::Result::eErrorInvalidParameter:
			return "sl::eErrorInvalidParameter";
		case sl::Result::eErrorMissingConstants:
			return "sl::eErrorMissingConstants";
		case sl::Result::eErrorDuplicatedConstants:
			return "sl::eErrorDuplicatedConstants";
		case sl::Result::eErrorMissingOrInvalidAPI:
			return "sl::eErrorMissingOrInvalidAPI";
		case sl::Result::eErrorCommonConstantsMissing:
			return "sl::eErrorCommonConstantsMissing";
		case sl::Result::eErrorUnsupportedInterface:
			return "sl::eErrorUnsupportedInterface";
		case sl::Result::eErrorFeatureMissing:
			return "sl::eErrorFeatureMissing";
		case sl::Result::eErrorFeatureNotSupported:
			return "sl::eErrorFeatureNotSupported";
		case sl::Result::eErrorFeatureMissingHooks:
			return "sl::eErrorFeatureMissingHooks";
		case sl::Result::eErrorFeatureFailedToLoad:
			return "sl::eErrorFeatureFailedToLoad";
		case sl::Result::eErrorFeatureWrongPriority:
			return "sl::eErrorFeatureWrongPriority";
		case sl::Result::eErrorFeatureMissingDependency:
			return "sl::eErrorFeatureMissingDependency";
		case sl::Result::eErrorFeatureManagerInvalidState:
			return "sl::eErrorFeatureManagerInvalidState";
		case sl::Result::eErrorInvalidState:
			return "sl::eErrorInvalidState";
		case sl::Result::eWarnOutOfVRAM:
			return "sl::eWarnOutOfVRAM";
		default:
			return "sl::eUnknown";
	}
}

void StreamlineContext::initialize(bool d3d12) {
	StreamlineContext::get().is_game = true;
	if (Engine::get_singleton()->is_editor_hint() || Engine::get_singleton()->is_project_manager_hint()) {
		StreamlineContext::get().is_game = false;
	}

	if (StreamlineContext::get().slInit != nullptr) {
		return; // already initialized.
	}

	StreamlineContext::get().load_functions(d3d12);
	if (StreamlineContext::get().slInit == nullptr) {
		return;
	}

	sl::Preferences pref;

	Vector<sl::Feature> featuresToLoad;

	if (StreamlineContext::get().is_game) {
		featuresToLoad.push_back(sl::kFeaturePCL);
		featuresToLoad.push_back(sl::kFeatureReflex);
		// DLSS-G intercepts swapchain creation even when frame generation is off.
		// Native subwindows need independent Vulkan swapchains.
		if (bool(GLOBAL_GET("display/window/subwindows/embed_subwindows"))) {
			featuresToLoad.push_back(sl::kFeatureDLSS_G);
		}

		if (bool(GLOBAL_GET("rendering/streamline/streamline_imgui"))) {
			featuresToLoad.push_back(sl::kFeatureImGUI);
		}
	}
	featuresToLoad.push_back(sl::kFeatureDLSS);
	featuresToLoad.push_back(sl::kFeatureDLSS_RR); // DLSS Ray Reconstruction
	featuresToLoad.push_back(sl::kFeatureNIS);

	pref.featuresToLoad = featuresToLoad.ptr();
	pref.numFeaturesToLoad = featuresToLoad.size();

	pref.renderAPI = d3d12 ? sl::RenderAPI::eD3D12 : sl::RenderAPI::eVulkan;
	pref.applicationId = CLAMP(int64_t(GLOBAL_GET("rendering/streamline/application_id")), 0, int64_t(UINT32_MAX));
	pref.flags = sl::PreferenceFlags::eUseFrameBasedResourceTagging | sl::PreferenceFlags::eDisableCLStateTracking;

	if (bool(GLOBAL_GET("rendering/streamline/streamline_log"))) {
		pref.logLevel = sl::LogLevel::eVerbose;
		pref.showConsole = true;
	} else {
		pref.logLevel = sl::LogLevel::eOff;
		pref.showConsole = false;
	}
	sl::Result result = StreamlineContext::get().slInit(pref, sl::kSDKVersion);
	if (result != sl::Result::eOk) {
#ifdef _WIN32
		FreeLibrary(static_cast<HMODULE>(StreamlineContext::get().interposer));
#endif
		StreamlineContext::get() = StreamlineContext();
		ERR_FAIL_MSG(StreamlineContext::result_to_string(result));
	}
}

#endif
