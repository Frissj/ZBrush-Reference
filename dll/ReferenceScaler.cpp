// ReferenceScaler64.dll
// Helper for ReferenceScaler.txt. ZScript cannot resize images, so this DLL
// renders the reference image, scaled and positioned, into a document-sized
// PNG that the script imports as a texture and paints in with Color > FillLayer.
//
// All functions use the ZScript [FileExecute] calling convention and return
// 1 on success or a negative error code. Files live next to the DLL.
//
// Build (Linux, mingw-w64): see build.sh.

#include <windows.h>
#include <tlhelp32.h>
#include <winternl.h>
#include <shlwapi.h>
#include <psapi.h>
#include <gdiplus.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <array>
#include <vector>
#include <unordered_map>
#include <map>
#include <tuple>
#include <algorithm>
#include <cmath>
#include <emmintrin.h>
#include <thread>
#include <atomic>
#include <ppl.h>
#include <memory>
#include "AutoFit.h"
#include "AutoFitFeatures.h"
#include "AutoFitGeometry.h"
#include "AutoFitProfile.h"
#include "ZbNative.h"

// Windows' headers define these as macros (rpcndr.h), which MSVC sees.
#undef small
#undef near

#define ZFUNC extern "C" __declspec(dllexport) float
ZFUNC RSStatus(char*, double, char*, int, char*, int, char**);

static ULONG_PTR gGdiplusToken = 0;

// Folder containing this DLL, with a trailing backslash.
static std::wstring DllFolder()
{
	HMODULE module = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(&DllFolder), &module);
	wchar_t path[MAX_PATH];
	DWORD len = GetModuleFileNameW(module, path, MAX_PATH);
	std::wstring folder(path, len);
	size_t slash = folder.find_last_of(L"\\/");
	return slash == std::wstring::npos ? L"" : folder.substr(0, slash + 1);
}

// Where the DLL writes (frames, logs, this computer's settings): its own
// folder, or, when that cannot be written (installed in ZBrush's ZStartup
// folder without admin rights), C:\\Users\\Public\\Documents\\Jef\\. The
// script asks RSDataFolder which, to find frame0.png.
static std::wstring gDataFolder;

// Deletes a folder and everything in it, as far as Windows allows (a loaded
// DLL stays).
static void DeleteTree(const std::wstring& dir)
{
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW((dir + L"*").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			const std::wstring name = fd.cFileName;
			if (name == L"." || name == L"..")
				continue;
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				DeleteTree(dir + name + L"\\");
			else
				DeleteFileW((dir + name).c_str());
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	RemoveDirectoryW(dir.c_str());
}

// Moves the settings and logs of a folder from before the rename to Jef
// (build 266) into its new one: each file the new folder does not have yet,
// but not the old DLL, its install record or its frames. Then deletes the
// old folder.
static void MoveOldData(const std::wstring& from, const std::wstring& to)
{
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW((from + L"*").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		const std::wstring name = fd.cFileName;
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			continue;
		const size_t dot = name.find_last_of(L'.');
		const std::wstring ext = dot == std::wstring::npos ? L"" : name.substr(dot);
		if (_wcsicmp(ext.c_str(), L".dll") == 0 || _wcsicmp(ext.c_str(), L".old") == 0 || _wcsicmp(name.c_str(), L"source.txt") == 0 ||
			_wcsicmp(name.c_str(), L"build.txt") == 0 || _wcsicmp(name.c_str(), L"trash.psd") == 0)
			continue;
		CopyFileW((from + name).c_str(), (to + name).c_str(), TRUE);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	DeleteTree(from);
}

static std::wstring DataFolder()
{
	if (!gDataFolder.empty())
		return gDataFolder;
	const std::wstring own = DllFolder(), test = own + L"write_test.tmp";
	HANDLE h = CreateFileW(test.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
	if (h != INVALID_HANDLE_VALUE) {
		CloseHandle(h);
		gDataFolder = own;
	} else {
		CreateDirectoryW(L"C:\\Users\\Public\\Documents\\Jef", nullptr);
		gDataFolder = L"C:\\Users\\Public\\Documents\\Jef\\";
		// Settings from before the rename (build 266), when it was JRef.
		MoveOldData(L"C:\\Users\\Public\\Documents\\JRef\\", gDataFolder);
	}
	return gDataFolder;
}

// 1 when the DLL writes to C:\\Users\\Public\\Documents\\Jef\\, 0 when to its own
// folder.
extern "C" __declspec(dllexport) float RSDataFolder(char*, double, char*, int, char*, int, char**)
{
	return DataFolder() == DllFolder() ? 0.0f : 1.0f;
}

static std::wstring Widen(const char* text)
{
	int len = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
	if (len <= 0)
		return L"";
	std::wstring out(len - 1, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text, -1, &out[0], len);
	return out;
}

// A Jef project: the folder ("<images folder>\\Jef\\", JRef\\ before build
// 266) where a project's views (project.jef), outlines, display settings and copies of its images
// are kept, so it can be copied to another computer with the images. The last
// one opened is reopened next time (last_project.txt next to the DLL).
// Without one, the DLL's folder holds them.
static std::wstring gProjectDir;
static bool gProjectTried = false;

static std::wstring ProjectFolder()
{
	if (!gProjectTried) {
		gProjectTried = true;
		if (FILE* f = _wfopen((DataFolder() + L"last_project.txt").c_str(), L"rb")) {
			char buf[1024] = {0};
			buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0;
			fclose(f);
			std::string dir = buf;
			while (!dir.empty() && (dir.back() == '\n' || dir.back() == '\r'))
				dir.pop_back();
			const std::wstring w = Widen(dir.c_str());
			const DWORD attr = w.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(w.c_str());
			if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
				gProjectDir = w;
		}
	}
	return gProjectDir.empty() ? DataFolder() : gProjectDir;
}

// An image path as stored: relative ones are in the project folder.
static std::wstring ResolveImage(const std::string& path)
{
	const bool absolute = path.size() > 1 && (path[1] == ':' || (path[0] == '\\' && path[1] == '\\'));
	return absolute ? Widen(path.c_str()) : ProjectFolder() + Widen(path.c_str());
}

static void StartGdiplus()
{
	if (gGdiplusToken)
		return;
	Gdiplus::GdiplusStartupInput input;
	Gdiplus::GdiplusStartup(&gGdiplusToken, &input, nullptr);
}

// The reference path is kept in reference_path.txt so it survives ZBrush
// unloading the DLL between calls.
static std::wstring ConfigPath()
{
	return DataFolder() + L"reference_path.txt";
}

// Saves the frame as PNG with GDI+'s built-in encoder.
static bool WritePng(const std::wstring& path, Gdiplus::Bitmap& frame)
{
	UINT count = 0, size = 0;
	Gdiplus::GetImageEncodersSize(&count, &size);
	if (size == 0)
		return false;
	Gdiplus::ImageCodecInfo* codecs = static_cast<Gdiplus::ImageCodecInfo*>(malloc(size));
	Gdiplus::GetImageEncoders(count, size, codecs);
	bool saved = false;
	for (UINT i = 0; i < count; ++i) {
		if (wcscmp(codecs[i].MimeType, L"image/png") == 0) {
			saved = frame.Save(path.c_str(), &codecs[i].Clsid, nullptr) == Gdiplus::Ok;
			break;
		}
	}
	free(codecs);
	return saved;
}

// text: a line for nav_log.txt (the script logs each Live check). Returns 1.
ZFUNC RSLog(char* text, double, char*, int, char*, int, char**)
{
	if (!text)
		return -1;
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu %s\n", GetTickCount(), text);
		fclose(f);
	}
	return 1;
}

// The anchor (model scale, x, y and rotation x, y, z recorded by Anchor) is
// kept in anchor.txt next to the DLL, so it survives script reloads and new
// builds, whose sliders start empty.
static void ViewsDefaultChanged(const double* anchor, const char* imagePath);

static std::wstring AnchorPath()
{
	return ProjectFolder() + L"anchor.txt";
}

// text: "scale x y rx ry rz". Returns 1, or -1 if it cannot be saved.
ZFUNC RSAnchorSave(char* text, double, char*, int, char*, int, char**)
{
	double v[6];
	if (!text || sscanf(text, "%lf %lf %lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
		return -1;
	FILE* f = _wfopen(AnchorPath().c_str(), L"wb");
	if (!f)
		return -1;
	fprintf(f, "%.6f %.6f %.6f %.6f %.6f %.6f\n", v[0], v[1], v[2], v[3], v[4], v[5]);
	fclose(f);
	ViewsDefaultChanged(v, nullptr);
	return 1;
}

// text: "0" to "5", which saved anchor value. Returns it, or 0 if none.
ZFUNC RSAnchorGet(char* text, double, char*, int, char*, int, char**)
{
	const int i = text ? atoi(text) : -1;
	double v[6] = {0, 0, 0, 0, 0, 0};
	if (i < 0 || i > 5)
		return 0;
	if (FILE* f = _wfopen(AnchorPath().c_str(), L"rb")) {
		if (fscanf(f, "%lf %lf %lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
			v[0] = 0;
		fclose(f);
	}
	return v[0] > 0 ? static_cast<float>(v[i]) : 0;
}

// The DLL's build number, so the script can tell when ZBrush still has an
// older DLL loaded (the overlay keeps it loaded until ZBrush closes).
static const int kDllBuild = 282;

ZFUNC RSVersion(char*, double, char*, int, char*, int, char**)
{
	return kDllBuild;
}

// ---------------------------------------------------------------------------
// The live reference ("the overlay")
// ---------------------------------------------------------------------------
// The reference is composited into what ZBrush puts on screen (see "Native
// display"), behind the model. Its layout is kept in overlay pixels: the
// document at ZBrush's canvas zoom, (0, 0) at the document's top left. The
// DLL pins itself when the overlay starts, since ZBrush may unload it
// between [FileExecute] calls while its threads still run.

struct OverlayState {
	double screenX = 0, screenY = 0;  // screen position of document (0, 0)
	double pixelsPerDoc = 1;          // ZBrush's canvas zoom: window pixels per document pixel
	double docW = 0, docH = 0;
	double ratio = 1, px = 0, py = 0, ax = 0, ay = 0;
	// Rotation offset, in anchored document pixels: how far rotating has
	// moved the model away from the reference. Added to the anchor.
	double offX = 0, offY = 0;
	// The image's own adjustment (Adjust Image): width and height scale, and
	// its centre's shift in anchored document pixels, and its turn about its
	// centre in degrees (clockwise on screen).
	double imgSX = 1, imgSY = 1, imgX = 0, imgY = 0, imgRot = 0;
	// The image's zoom over ratio: turning holds the image's size
	// (FollowCamera), while ZBrush's perspective changes its scale. Only for
	// showing the image; ratio stays ZBrush's, for the silhouettes and depth.
	double fix = 1;
	int alpha = 128;
	bool visible = false;
};

// The test suite (dll\test\TrackTest.cpp, which compiles this file) drives
// the tracking without ZBrush: the camera's axes and pivot depth come from
// gTestCam instead of ZBrush's memory, nothing is eased over time, and no
// frames are saved.
static bool gTesting = false;
static struct { double d[3][3]; double pivot; } gTestCam = {};

static CRITICAL_SECTION gOverlayLock;
static bool gOverlayLockReady = false;
static OverlayState gOverlay;
static HWND gOverlayWnd = nullptr;
static DWORD gOverlayThreadId = 0;
static const UINT WM_RS_REDRAW = WM_APP + 1;
static const UINT WM_RS_AUTOFIT = WM_APP + 3;
static int AutoFitOnOverlay();


static BOOL CALLBACK FindZBrushWindow(HWND wnd, LPARAM param)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(wnd, &pid);
	if (pid != GetCurrentProcessId() || !IsWindowVisible(wnd) || GetWindow(wnd, GW_OWNER))
		return TRUE;
	RECT r;
	GetWindowRect(wnd, &r);
	HWND* best = reinterpret_cast<HWND*>(param);
	RECT b = {0, 0, 0, 0};
	if (*best)
		GetWindowRect(*best, &b);
	if ((r.right - r.left) * (r.bottom - r.top) > (b.right - b.left) * (b.bottom - b.top))
		*best = wnd;
	return TRUE;
}


struct Buffer32 {
	HDC dc = nullptr;
	HBITMAP bmp = nullptr;
	HGDIOBJ old = nullptr;
	unsigned char* bits = nullptr;  // B, G, R, A, top-down
	int w = 0, h = 0;
	bool Resize(int nw, int nh)
	{
		if (nw == w && nh == h && dc)
			return true;
		Free();
		BITMAPINFO bi = {};
		bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
		bi.bmiHeader.biWidth = nw;
		bi.bmiHeader.biHeight = -nh;
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;
		bi.bmiHeader.biCompression = BI_RGB;
		HDC screen = GetDC(nullptr);
		dc = CreateCompatibleDC(screen);
		void* p = nullptr;
		bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
		ReleaseDC(nullptr, screen);
		if (!bmp) {
			DeleteDC(dc);
			dc = nullptr;
			return false;
		}
		old = SelectObject(dc, bmp);
		bits = static_cast<unsigned char*>(p);
		w = nw;
		h = nh;
		return true;
	}
	void Free()
	{
		if (dc) {
			SelectObject(dc, old);
			DeleteObject(bmp);
			DeleteDC(dc);
		}
		dc = nullptr;
		bits = nullptr;
		w = h = 0;
	}
};


static Buffer32 gRefLayer;

// ZBrush's internals found (ZbNative.h) and its blit replaced; its camera
// reads; its main window.
static bool gNativeOk = false, gCamOk = false;
static HWND gZBrushWnd = nullptr;
// What the canvas showed, per overlay pixel, as the worker last copied it from
// the blits (CopyKeyShare): 255 the empty canvas, 0 the model, 128 something
// of ZBrush's drawn over the canvas.
static std::vector<unsigned char> gKeyShare;
static int gKeyW = 0, gKeyH = 0;
static double gFps = 0, gMagentaShare = 0, gModelPixels = 0;

static bool CursorOverOverlay(POINT pt, const OverlayState& st)
{
	return st.visible && pt.x >= st.screenX && pt.y >= st.screenY &&
		pt.x < st.screenX + st.docW * st.pixelsPerDoc && pt.y < st.screenY + st.docH * st.pixelsPerDoc;
}

static bool ZBrushInFront()
{
	DWORD pid = 0;
	GetWindowThreadProcessId(GetForegroundWindow(), &pid);
	return pid == GetCurrentProcessId();
}

// A mouse button is down (ZBrush turns, pans and zooms only then, or in the
// snap animation just after).
static bool Dragging()
{
	return ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000) != 0;
}

// Adjust Image: while on, mouse buttons on the canvas go to the image (ZBrush
// does not see them): drag inside it to move it, drag a corner (or drag with
// the right button) to scale it about its centre, click off it to finish.
// A low-level mouse and keyboard hook takes them, on its own thread so
// ZBrush's drawing never delays the system's input: ZBrush reads the buttons'
// state as well as their messages, and only a low-level hook keeps both from
// it.
static volatile bool gAdjust = false;
static volatile bool gAdjustEscape = false;  // Esc pressed or clicked off the image: the worker turns Adjust Image off
static bool gAdjustEatUp = false;  // the click that ended Adjust Image: ZBrush sees neither its down nor its up
static volatile LONG gAdjustUndoKey = 0;  // Ctrl+Z 1 (undo), 2 (redo): the key hook asks, the worker does it
static HHOOK gMouseHook = nullptr, gKeyHook = nullptr;
static bool AdjustMouse(WPARAM wp, POINT pt);
static bool CanvasAt(POINT screen);

static LRESULT CALLBACK MouseHook(int code, WPARAM wp, LPARAM lp)
{
	if (code != HC_ACTION || (!gAdjust && !gAdjustEatUp))
		return CallNextHookEx(gMouseHook, code, wp, lp);
	const MSLLHOOKSTRUCT* m = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
	bool eaten = false;
	EnterCriticalSection(&gOverlayLock);
	if (gAdjustEatUp && (wp == WM_LBUTTONUP || wp == WM_RBUTTONUP)) {
		gAdjustEatUp = false;
		eaten = true;
	} else if (gAdjust) {
		eaten = AdjustMouse(wp, m->pt);
	}
	LeaveCriticalSection(&gOverlayLock);
	return eaten ? 1 : CallNextHookEx(gMouseHook, code, wp, lp);
}

static LRESULT CALLBACK KeyHook(int code, WPARAM wp, LPARAM lp)
{
	if (code == HC_ACTION && gAdjust) {
		const KBDLLHOOKSTRUCT* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
		const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
		if (k->vkCode == VK_ESCAPE && down)
			gAdjustEscape = true;
		// Adjust Image's own undo and redo, which ZBrush does not see (its
		// undo would take back sculpting instead).
		if ((k->vkCode == 'Z' || k->vkCode == 'Y') && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && ZBrushInFront()) {
			if (down)
				gAdjustUndoKey = k->vkCode == 'Y' || (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 2 : 1;
			return 1;
		}
	}
	return CallNextHookEx(gKeyHook, code, wp, lp);
}

static DWORD WINAPI HookThread(LPVOID)
{
	gKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyHook, GetModuleHandleW(nullptr), 0);
	gMouseHook = SetWindowsHookExW(WH_MOUSE_LL, MouseHook, GetModuleHandleW(nullptr), 0);
	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0)
		DispatchMessageW(&msg);
	return 0;
}

// The reference as mip levels (each half the size of the one before), so it
// can be resampled for any zoom quickly and without aliasing.
struct Level {
	std::vector<uint32_t> px;  // B, G, R, A
	int w = 0, h = 0;
};

// The image the overlay shows: the showing view's (empty: none). Kept
// apart from the canvas-fill reference so the overlay shows only view images.
static std::string gOverlayPath;

// Mip levels of an image, cached for the few images on show (PureRef's
// multiview shows four at once), reloaded when the file changes (a project's
// "Front.png" replaced by another image). Used by the overlay thread only.
// The levels live on the heap so their address stays put while the cache's
// entries move (the GPU's textures go by serial, one per image loaded).
struct ImageCache {
	std::wstring path;
	std::shared_ptr<std::vector<Level>> levels;
	DWORD usedAt;
	FILETIME written;
	unsigned serial;
};
static unsigned gImageSerial = 0;

static FILETIME WrittenAt(const std::wstring& path)
{
	WIN32_FILE_ATTRIBUTE_DATA data = {};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
		return FILETIME{0, 0};
	return data.ftLastWriteTime;
}
static std::vector<ImageCache> gImages;

static bool LoadLevels(const std::wstring& path, std::vector<Level>& levels)
{
	levels.clear();
	StartGdiplus();
	Gdiplus::Bitmap* image = Gdiplus::Bitmap::FromFile(path.c_str());
	if (!image || image->GetLastStatus() != Gdiplus::Ok || image->GetWidth() == 0) {
		delete image;
		return false;
	}
	Level top;
	top.w = image->GetWidth();
	top.h = image->GetHeight();
	top.px.resize(static_cast<size_t>(top.w) * top.h);
	Gdiplus::Rect r(0, 0, top.w, top.h);
	Gdiplus::BitmapData data;
	if (image->LockBits(&r, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
		delete image;
		return false;
	}
	for (int y = 0; y < top.h; ++y)
		memcpy(&top.px[static_cast<size_t>(y) * top.w], static_cast<BYTE*>(data.Scan0) + y * data.Stride, top.w * 4);
	image->UnlockBits(&data);
	delete image;
	levels.push_back(std::move(top));
	while (levels.back().w > 16 && levels.back().h > 16) {
		const Level& a = levels.back();
		Level b;
		b.w = a.w / 2;
		b.h = a.h / 2;
		b.px.resize(static_cast<size_t>(b.w) * b.h);
		for (int y = 0; y < b.h; ++y)
			for (int x = 0; x < b.w; ++x) {
				const uint32_t* p = &a.px[static_cast<size_t>(y * 2) * a.w + x * 2];
				uint32_t out = 0;
				for (int c = 0; c < 32; c += 8) {
					const uint32_t sum = ((p[0] >> c) & 255) + ((p[1] >> c) & 255) + ((p[a.w] >> c) & 255) + ((p[a.w + 1] >> c) & 255);
					out |= ((sum + 2) / 4) << c;
				}
				b.px[static_cast<size_t>(y) * b.w + x] = out;
			}
		levels.push_back(std::move(b));
	}
	return true;
}

// The levels of the image at path (UTF-8), loading it if needed, or null.
static const std::vector<Level>* LevelsFor(const std::string& path)
{
	if (path.empty())
		return nullptr;
	const std::wstring w = ResolveImage(path);
	const FILETIME written = WrittenAt(w);
	for (size_t i = 0; i < gImages.size(); ++i) {
		ImageCache& c = gImages[i];
		if (c.path != w)
			continue;
		if (CompareFileTime(&c.written, &written) == 0) {
			c.usedAt = GetTickCount();
			return c.levels->empty() ? nullptr : c.levels.get();
		}
		gImages.erase(gImages.begin() + i);
		break;
	}
	if (gImages.size() >= 4) {
		size_t oldest = 0;
		for (size_t i = 1; i < gImages.size(); ++i)
			if (static_cast<int>(gImages[i].usedAt - gImages[oldest].usedAt) < 0)
				oldest = i;
		gImages.erase(gImages.begin() + oldest);
	}
	gImages.push_back({w, std::make_shared<std::vector<Level>>(), GetTickCount(), written, ++gImageSerial});
	LoadLevels(w, *gImages.back().levels);
	return gImages.back().levels->empty() ? nullptr : gImages.back().levels.get();
}

// The cache entry holding these levels (null if gone), for the GPU's copy.
static const ImageCache* ImageEntry(const std::vector<Level>* levels)
{
	for (const ImageCache& c : gImages)
		if (c.levels.get() == levels)
			return &c;
	return nullptr;
}

static int gImgW = 0, gImgH = 0;  // the shown image's size (0: none)

// The image's rectangle on the overlay, in overlay pixels: fitted to the
// document and centred (as in RSRender), adjusted by Adjust Image, scaled by
// ratio about the anchored model position and moved with the model.
// Returns false if no image is shown.
static bool ImageRectFor(const OverlayState& st, int iw, int ih, double& x0, double& y0, double& w, double& h)
{
	if (iw <= 0 || ih <= 0 || st.docW < 1 || st.docH < 1)
		return false;
	const double imgW = iw, imgH = ih;
	const double fit = (st.docW / imgW < st.docH / imgH) ? st.docW / imgW : st.docH / imgH;
	const double baseW = imgW * fit * st.imgSX, baseH = imgH * fit * st.imgSY;
	const double cx = st.docW * 0.5 + st.imgX, cy = st.docH * 0.5 + st.imgY;
	const double k = st.pixelsPerDoc, r = st.ratio * st.fix;
	x0 = (st.px + r * (cx - baseW * 0.5 - st.ax - st.offX)) * k;
	y0 = (st.py + r * (cy - baseH * 0.5 - st.ay - st.offY)) * k;
	w = baseW * r * k;
	h = baseH * r * k;
	return true;
}

static const double kPi = 3.14159265358979;

// Overlay point (x, y) in the rectangle's own frame (unturned), relative to
// its centre, for an image turned by deg about its centre.
static void Unturn(double x0, double y0, double w, double h, double deg, double x, double y, double& lx, double& ly)
{
	const double a = deg * kPi / 180, c = cos(a), s = sin(a);
	const double dx = x - (x0 + w * 0.5), dy = y - (y0 + h * 0.5);
	lx = dx * c + dy * s;
	ly = -dx * s + dy * c;
}

// A point in the rectangle's own frame (relative to its centre) on the overlay.
static void Turn(double x0, double y0, double w, double h, double deg, double lx, double ly, double& x, double& y)
{
	const double a = deg * kPi / 180, c = cos(a), s = sin(a);
	x = x0 + w * 0.5 + lx * c - ly * s;
	y = y0 + h * 0.5 + lx * s + ly * c;
}

// The same for the image the overlay shows (the showing view's).
static bool ImageRect(const OverlayState& st, double& x0, double& y0, double& w, double& h)
{
	return ImageRectFor(st, gImgW, gImgH, x0, y0, w, h);
}


static void SaveAdjustToView();

// The handles sit round the image's centre (kept on the canvas when the
// centre is off it), so they are in reach however far the image is zoomed:
// the middle square moves, the handle along the image's width scales it
// across, the one along its height up and down, the one between them both
// ways equally (Shift: each way on its own), and the ring turns it (Shift in
// steps of 15 degrees). Dragging elsewhere on the image moves it, a right
// drag scales it about its centre, a click off it ends Adjust Image.
// 0 none, 1 moving, 2 the two-way handle, 3 right drag, 4 width, 5 height,
// 6 the ring, 7 and 8 the width and height move arrows.
static int gAdjustDrag = 0;
static POINT gAdjustDown;
static double gAdjustGX = 0, gAdjustGY = 0;  // the handles' centre on the overlay, as the drag began
static const double kArm = 105, kRing = 155;  // handle and ring distances from it, overlay pixels
// The scale handles apply this share of the cursor's own scaling, so a
// small movement makes a small change (before build 274, with 70 pixel
// arms and the full scaling, each pixel scaled the image about 1.4%).
static const double kScaleGain = 0.5;
// The move arrows past the width and height handles: from kArm + kArrowFrom
// to the tip at kArm + kArrowTip (inside the ring), grabbed round kArrowMid.
static const double kArrowFrom = 16, kArrowBase = 25, kArrowTip = 43, kArrowMid = 29;

// The image's adjustment, for Ctrl+Z (and Ctrl+Shift+Z) while Adjust Image is on.
struct AdjustState {
	double sx, sy, x, y, rot;
	bool operator==(const AdjustState& o) const { return sx == o.sx && sy == o.sy && x == o.x && y == o.y && rot == o.rot; }
};
static AdjustState gAdjust0;
static std::vector<AdjustState> gAdjustUndo, gAdjustRedo;
static int gAdjustUndoView = -1;  // the view the steps are for

static AdjustState AdjustNow()
{
	const OverlayState& s = gOverlay;
	return {s.imgSX, s.imgSY, s.imgX, s.imgY, s.imgRot};
}

static void AdjustApply(const AdjustState& a)
{
	OverlayState& s = gOverlay;
	s.imgSX = a.sx;
	s.imgSY = a.sy;
	s.imgX = a.x;
	s.imgY = a.y;
	s.imgRot = a.rot;
}

// Keeps a step to undo (before a change). Caller holds the lock.
static int ActiveViewSlot();

static void AdjustRemember(const AdjustState& before)
{
	if (gAdjustUndoView != ActiveViewSlot()) {
		gAdjustUndo.clear();
		gAdjustRedo.clear();
		gAdjustUndoView = ActiveViewSlot();
	}
	gAdjustUndo.push_back(before);
	if (gAdjustUndo.size() > 100)
		gAdjustUndo.erase(gAdjustUndo.begin());
	gAdjustRedo.clear();
}

// The handles' centre on the overlay, for the image's rectangle x0, y0, w,
// h (overlay pixels): the image's centre, kept far enough inside the
// viewport for the ring.
static void ViewportRect(int w, int h, int& x0, int& y0, int& x1, int& y1);

static void GizmoCentre(const OverlayState& st, double x0, double y0, double w, double h, double& gx, double& gy)
{
	const int ow = static_cast<int>(st.docW * st.pixelsPerDoc + 0.5), oh = static_cast<int>(st.docH * st.pixelsPerDoc + 0.5);
	int vx0, vy0, vx1, vy1;
	ViewportRect(ow, oh, vx0, vy0, vx1, vy1);
	const double m = kRing + 12;
	gx = x0 + w * 0.5;
	gy = y0 + h * 0.5;
	if (vx1 - vx0 > 2 * m)
		gx = std::max(vx0 + m, std::min(vx1 - m, gx));
	if (vy1 - vy0 > 2 * m)
		gy = std::max(vy0 + m, std::min(vy1 - m, gy));
}

// The image fitted to the document, before Adjust Image, in document pixels.
static bool FitSize(const OverlayState& st, double& w, double& h)
{
	if (gImgW <= 0 || gImgH <= 0 || st.docW < 1 || st.docH < 1)
		return false;
	const double fit = (st.docW / gImgW < st.docH / gImgH) ? st.docW / gImgW : st.docH / gImgH;
	w = gImgW * fit;
	h = gImgH * fit;
	return true;
}

// Handles a mouse event in Adjust Image mode. Caller holds the lock.
// Returns true if ZBrush must not see it.
static bool AdjustMouse(WPARAM wp, POINT pt)
{
	OverlayState& st = gOverlay;
	const double k = st.pixelsPerDoc;
	switch (wp) {
	case WM_LBUTTONDOWN:
	case WM_RBUTTONDOWN: {
		double x0, y0, w, h;
		if (gAdjustDrag || !ZBrushInFront() || !CursorOverOverlay(pt, st) || !ImageRect(st, x0, y0, w, h))
			return false;
		// ZBrush's menus and popups over the canvas: those clicks go to
		// ZBrush. Every other click on the canvas is Adjust Image's, so ZBrush
		// never turns the camera (or sculpts) while it is on, the model
		// included.
		if (!CanvasAt(pt))
			return false;
		// Overlay pixels from here on.
		const double mx = pt.x - st.screenX, my = pt.y - st.screenY;
		double gx, gy;
		GizmoCentre(st, x0, y0, w, h, gx, gy);
		double lx, ly;
		Unturn(x0, y0, w, h, st.imgRot, mx, my, lx, ly);
		const bool inside = fabs(lx) <= w * 0.5 && fabs(ly) <= h * 0.5;
		// Distances from the handles, in the image's own frame about the
		// handles' centre (turned with the image).
		double hx, hy;
		Unturn(gx - w * 0.5, gy - h * 0.5, w, h, st.imgRot, mx, my, hx, hy);
		auto onHandle = [&](double ax, double ay) { return hypot(hx - ax, hy - ay) < 16; };
		const double fromG = hypot(hx, hy);
		int drag = 0;
		if (wp == WM_RBUTTONDOWN)
			drag = inside || fromG < kRing + 10 ? 3 : 0;
		else if (fabs(hx) < 14 && fabs(hy) < 14)
			drag = 1;
		else if (onHandle(kArm, 0))
			drag = 4;
		else if (onHandle(0, kArm))
			drag = 5;
		else if (onHandle(kArm * 0.7, kArm * 0.7))
			drag = 2;
		else if (onHandle(kArm + kArrowMid, 0))
			drag = 7;
		else if (onHandle(0, kArm + kArrowMid))
			drag = 8;
		else if (fabs(fromG - kRing) < 11)
			drag = 6;
		else if (inside)
			drag = 1;
		if (!drag) {
			// Off the image: Adjust Image ends, as with Esc.
			gAdjustEscape = true;
			gAdjustEatUp = true;
			return true;
		}
		gAdjust0 = AdjustNow();
		gAdjustDown = pt;
		gAdjustGX = gx;
		gAdjustGY = gy;
		gAdjustDrag = drag;
		return true;
	}
	case WM_MOUSEMOVE: {
		double bw, bh;
		const double r = st.ratio * st.fix;
		if (!gAdjustDrag || r <= 0 || k <= 0 || !FitSize(st, bw, bh))
			return false;
		const AdjustState& a = gAdjust0;
		AdjustState n = a;
		const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
		// The mouse, as the drag began and now, from the handles' centre in
		// the image's own frame (overlay pixels).
		const double gx = gAdjustGX + st.screenX, gy = gAdjustGY + st.screenY;
		const double turn = a.rot * kPi / 180, c = cos(turn), s = sin(turn);
		const double dx0 = gAdjustDown.x - gx, dy0 = gAdjustDown.y - gy, dx1 = pt.x - gx, dy1 = pt.y - gy;
		const double lx0 = dx0 * c + dy0 * s, ly0 = -dx0 * s + dy0 * c;
		const double lx1 = dx1 * c + dy1 * s, ly1 = -dx1 * s + dy1 * c;
		const double minSX = 4 / (k * r * bw), minSY = 4 / (k * r * bh);
		auto ratioOf = [](double now, double was) { return fabs(was) > 2 ? std::max(0.01, 1 + (now / was - 1) * kScaleGain) : 1.0; };
		if (gAdjustDrag == 1) {
			// The drag in anchored document pixels.
			n.x += (pt.x - gAdjustDown.x) / (k * r);
			n.y += (pt.y - gAdjustDown.y) / (k * r);
		} else if (gAdjustDrag == 7 || gAdjustDrag == 8) {
			// An arrow: the drag along the image's own width (7) or height
			// (8) axis only, turned with the image.
			const double ux = gAdjustDrag == 7 ? c : -s, uy = gAdjustDrag == 7 ? s : c;
			const double along = (pt.x - gAdjustDown.x) * ux + (pt.y - gAdjustDown.y) * uy;
			n.x += along * ux / (k * r);
			n.y += along * uy / (k * r);
		} else if (gAdjustDrag == 2) {
			// Both ways by the same factor: the drag along the handle's
			// diagonal. Shift scales each way on its own.
			const double fx = shift ? ratioOf(lx1, lx0) : ratioOf(lx1 + ly1, lx0 + ly0);
			const double fy = shift ? ratioOf(ly1, ly0) : fx;
			n.sx = a.sx * fx;
			n.sy = a.sy * fy;
		} else if (gAdjustDrag == 3) {
			const double f = exp(((pt.x - gAdjustDown.x) - (pt.y - gAdjustDown.y)) / 800.0);
			n.sx = a.sx * f;
			n.sy = a.sy * f;
		} else if (gAdjustDrag == 4) {
			n.sx = a.sx * ratioOf(lx1, lx0);
		} else if (gAdjustDrag == 5) {
			n.sy = a.sy * ratioOf(ly1, ly0);
		} else {
			double deg = a.rot + (atan2(dy1, dx1) - atan2(dy0, dx0)) * 180 / kPi;
			if (shift)
				deg = 15 * floor(deg / 15 + 0.5);
			n.rot = deg - 360 * floor((deg + 180) / 360);
		}
		n.sx = std::max(minSX, std::min(100.0, n.sx));
		n.sy = std::max(minSY, std::min(100.0, n.sy));
		AdjustApply(n);
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
		return false;  // the cursor still moves
	}
	case WM_LBUTTONUP:
	case WM_RBUTTONUP:
		if (!gAdjustDrag)
			return false;
		gAdjustDrag = 0;
		if (!(AdjustNow() == gAdjust0))
			AdjustRemember(gAdjust0);
		SaveAdjustToView();
		return true;
	}
	return false;
}

// Ctrl+Z (undo) or Ctrl+Shift+Z (redo) of Adjust Image. Caller holds the lock.
static bool AdjustUndo(bool redo)
{
	if (gAdjustUndoView != ActiveViewSlot() || gAdjustDrag)
		return false;
	std::vector<AdjustState>& from = redo ? gAdjustRedo : gAdjustUndo;
	std::vector<AdjustState>& to = redo ? gAdjustUndo : gAdjustRedo;
	if (from.empty())
		return false;
	to.push_back(AdjustNow());
	AdjustApply(from.back());
	from.pop_back();
	SaveAdjustToView();
	return true;
}

// One step of drawing a layer: a rectangle filled (replacing what is there),
// or an image drawn over what is there, clipped to the rectangle, run on a
// Buffer32 (RunOps).
struct DrawOp {
	bool image = false;
	int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
	uint32_t argb = 0;                       // a fill's colour, premultiplied
	const std::vector<Level>* levels = nullptr;
	double ix = 0, iy = 0, iw = 0, ih = 0;  // where an image is drawn
	double rot = 0;                          // ... turned about its centre, degrees
	int alpha = 255;                         // an image's opacity
};

// The overlay pixels a turned rectangle covers.
static void TurnedBounds(double x0, double y0, double w, double h, double deg, double& bx0, double& by0, double& bx1, double& by1)
{
	bx0 = by0 = 1e30;
	bx1 = by1 = -1e30;
	for (int i = 0; i < 4; ++i) {
		double x, y;
		Turn(x0, y0, w, h, deg, (i & 1 ? 0.5 : -0.5) * w, (i & 2 ? 0.5 : -0.5) * h, x, y);
		bx0 = std::min(bx0, x);
		by0 = std::min(by0, y);
		bx1 = std::max(bx1, x);
		by1 = std::max(by1, y);
	}
}

static void FillOp(std::vector<DrawOp>& ops, int x0, int y0, int x1, int y1, uint32_t argb)
{
	DrawOp o;
	o.x0 = x0;
	o.y0 = y0;
	o.x1 = x1;
	o.y1 = y1;
	o.argb = argb;
	ops.push_back(o);
}

// The Adjust Image handles on a w x h overlay: the image's outline (dotted,
// turned with it), and round its centre the move square, the width, height
// and two-way handles on arms along the image's axes, and the turning ring.
static void DrawGizmo(const OverlayState& st, int w, int h, std::vector<DrawOp>& ops)
{
	double fx, fy, fw, fh;
	if (!ImageRect(st, fx, fy, fw, fh))
		return;
	const uint32_t orange = 0xFFFF9020u, light = 0xFFFFD0A0u;  // A, R, G, B as 0xAARRGGBB in the BGRA buffer
	auto dot = [&](double x, double y, int r, uint32_t col) {
		if (x < -r || y < -r || x > w + r || y > h + r)
			return;
		const int ix = static_cast<int>(floor(x)), iy = static_cast<int>(floor(y));
		FillOp(ops, ix - r, iy - r, ix + r + 1, iy + r + 1, col);
	};
	// The outline: a dot every 5 pixels, only where it is on the overlay.
	for (int e = 0; e < 4; ++e) {
		const double s0 = e & 1 ? 0.5 : -0.5;
		const double len = e < 2 ? fw : fh;
		for (double t = 0; t <= len; t += 5) {
			const double u = t / len - 0.5;
			double x, y;
			if (e < 2)
				Turn(fx, fy, fw, fh, st.imgRot, u * fw, s0 * fh, x, y);
			else
				Turn(fx, fy, fw, fh, st.imgRot, s0 * fw, u * fh, x, y);
			dot(x, y, 1, orange);
		}
	}
	double gx, gy;
	GizmoCentre(st, fx, fy, fw, fh, gx, gy);
	auto at = [&](double lx, double ly, double& x, double& y) { Turn(gx - fw * 0.5, gy - fh * 0.5, fw, fh, st.imgRot, lx, ly, x, y); };
	double x, y;
	for (double t = 18; t < kArm - 9; t += 4) {
		at(t, 0, x, y);
		dot(x, y, 1, orange);
		at(0, t, x, y);
		dot(x, y, 1, orange);
	}
	at(kArm, 0, x, y);
	dot(x, y, 8, orange);
	at(0, kArm, x, y);
	dot(x, y, 8, orange);
	at(kArm * 0.7, kArm * 0.7, x, y);
	dot(x, y, 8, light);
	// The move arrows, pointing out along each axis past its scale handle: a
	// short shaft, then a head filled with dots.
	for (int axis = 0; axis < 2; ++axis) {
		auto arrowAt = [&](double along, double side) {
			if (axis == 0)
				at(kArm + along, side, x, y);
			else
				at(side, kArm + along, x, y);
			return std::make_pair(x, y);
		};
		for (double t = kArrowFrom; t <= kArrowBase; t += 2) {
			const auto p = arrowAt(t, 0);
			dot(p.first, p.second, 2, orange);
		}
		const double len = kArrowTip - kArrowBase;
		for (double t = 0; t <= len; t += 1.5) {
			const double half = 11 * (1 - t / len);
			for (double sd = -half; sd <= half; sd += 1.5) {
				const auto p = arrowAt(kArrowBase + t, sd);
				dot(p.first, p.second, 1, orange);
			}
		}
	}
	for (int i = 0; i < 130; ++i) {
		const double a = i * 2 * kPi / 130;
		dot(gx + kRing * cos(a), gy + kRing * sin(a), 1, light);
	}
	FillOp(ops, static_cast<int>(gx) - 11, static_cast<int>(gy) - 11, static_cast<int>(gx) + 12, static_cast<int>(gy) + 12, orange);
	FillOp(ops, static_cast<int>(gx) - 7, static_cast<int>(gy) - 7, static_cast<int>(gx) + 8, static_cast<int>(gy) + 8, 0xFF202020u);
}

// Display: Classic shows the reference behind the model. PureRef shows it in
// a panel at one side of the canvas (right unless gPanelLeft), zoomed and
// panned with the camera as Classic would show it; with gMulti, two views
// (gMultiA above gMultiB) share the panel. Outside the panel the background
// shows gBackGrey.
static int gMode = 0, gPanelLeft = 0, gMulti = 1, gMultiA = 0, gMultiB = 3, gBackGrey = 48;
// 3D Auto Track: Multiview goes to the surface being looked at (SurfaceDepth),
// not only the band; on unless switched off (build 233).
static int gAuto3D = 1;
// Symmetry: the cells centre left to right on the middle of the model along
// its X axis through the point looked at (SymmetryMid), not on the point
// itself; on unless switched off (build 263).
static int gSymmetry = 1;
// Auto Persp: the script turns ZBrush's Persp on with PureRef Mode and off
// with Classic when this is on (only then: Persp set by hand stays).
static int gAutoPersp = 0;
// Multiview's four cells (top left, top right, bottom right, bottom left):
// a view slot each, or -1 for none.
static int gCells[4] = {0, 3, 4, 1};
// The reference's gamma and saturation, in percent (100 leaves it as is),
// from the plugin's sliders, saved in display.txt (the sliders start there).
static int gGamma = 100, gSat = 100;
// Model Opacity, in percent: under 100, Classic shows the reference through
// the model as Image Plane does (from the plugin's slider, saved likewise).
static int gModelOpacity = 75;
// Zoom Out, in percent: the panel's cells show the images this many times
// smaller than the canvas shows the model (Multiview slider, saved likewise).
static int gCellZoomOut = 200;
// Auto Persp: the Persp each mode last had (Classic, PureRef), restored when
// the mode changes. Build 229 set it on in PureRef and off in Classic each
// time, undoing Persp turned off by hand in PureRef.
static bool gPerspFor[2] = {false, true};
static const double kPanelShare = 0.35;  // of the canvas width

// The part of the document ZBrush's canvas shows (overlay pixels, x1 and y1
// past the end): a document larger than ZBrush's view has its edges under
// ZBrush's interface. ZBrush's view rect (NativeLayout); empty until the
// first blit, which means the whole document.
static int gViewX0 = 0, gViewY0 = 0, gViewX1 = 0, gViewY1 = 0;
static bool gRedrawPending = false;

static void ViewportRect(int w, int h, int& x0, int& y0, int& x1, int& y1)
{
	if (gViewX1 > gViewX0 && gViewY1 > gViewY0) {
		x0 = std::max(0, gViewX0);
		y0 = std::max(0, gViewY0);
		x1 = std::min(w, gViewX1);
		y1 = std::min(h, gViewY1);
	} else {
		x0 = y0 = 0;
		x1 = w;
		y1 = h;
	}
}

// The panel in overlay pixels (PureRef), at one side of the viewport.
static void PanelRect(int w, int h, int& x0, int& y0, int& pw, int& ph)
{
	int vx0, vy0, vx1, vy1;
	ViewportRect(w, h, vx0, vy0, vx1, vy1);
	pw = static_cast<int>((vx1 - vx0) * kPanelShare + 0.5);
	x0 = gPanelLeft ? vx0 : vx1 - pw;
	y0 = vy0;
	ph = vy1 - vy0;
}

// Layout and image of a view slot for the panel, from the current camera.
static bool ViewLayout(int slot, const OverlayState& st, OverlayState& out, std::string& path);
static bool MultiviewLayout(int slot, const OverlayState& st, OverlayState& out, std::string& path);
static int ActiveViewSlot();
// While held, CameraAxes gives every caller its first reading.
static bool gAxesHold = false, gAxesHeldSet = false;
static double gAxesHeld[3][3];

template <typename Fn>
static void ParallelRows(int y0, int y1, const Fn& fn);

// v / 255, rounded, for v up to 255 * 255.
static inline int Div255(int v)
{
	v += 128;
	return (v + (v >> 8)) >> 8;
}

// Draws an image (premultiplied, scaled by alpha) over dst, its rectangle at
// x0, y0 and dispW x dispH, only inside the clip rectangle. Rows are drawn in
// bands on every core, and opaque pixels or ones over nothing skip the blend:
// a zoom redraws the whole reference, which took 71 ms a step on one core with
// the image filling the canvas (bench, build 143), the lag seen zooming.
static void DrawLevels(Buffer32& dst, const std::vector<Level>& levels, double x0, double y0, double dispW, double dispH,
	int cx0, int cy0, int cx1, int cy1, int alphaScale, double rot = 0)
{
	if (dispW <= 0 || dispH <= 0 || levels.empty())
		return;
	// Smallest level still at least as large as the image on screen.
	size_t li = 0;
	while (li + 1 < levels.size() && levels[li + 1].w >= dispW && levels[li + 1].h >= dispH)
		++li;
	const Level& lv = levels[li];
	double bx0 = x0, by0 = y0, bx1 = x0 + dispW, by1 = y0 + dispH;
	if (rot != 0)
		TurnedBounds(x0, y0, dispW, dispH, rot, bx0, by0, bx1, by1);
	cx0 = std::max(cx0, std::max(0, static_cast<int>(floor(bx0))));
	cy0 = std::max(cy0, std::max(0, static_cast<int>(floor(by0))));
	cx1 = std::min(cx1, std::min(dst.w, static_cast<int>(ceil(bx1))));
	cy1 = std::min(cy1, std::min(dst.h, static_cast<int>(ceil(by1))));
	if (cx0 >= cx1 || cy0 >= cy1)
		return;
	// Gamma (on the unpremultiplied colour) and saturation.
	const bool adjust = gGamma != 100 || gSat != 100;
	unsigned char gammaLut[256];
	for (int i = 0; i < 256; ++i)
		gammaLut[i] = static_cast<unsigned char>(255 * pow(i / 255.0, 100.0 / gGamma) + 0.5);
	const int sat = gSat * 256 / 100;
	if (rot != 0) {
		// Turned: each pixel's place in the image, turned back about its centre.
		const double a = rot * kPi / 180, c = cos(a), s = sin(a), mx = x0 + dispW * 0.5, my = y0 + dispH * 0.5;
		uint32_t* out = reinterpret_cast<uint32_t*>(dst.bits);
		ParallelRows(cy0, cy1, [&](int ya, int yb) {
		for (int y = ya; y < yb; ++y) {
			uint32_t* row = out + static_cast<size_t>(y) * dst.w;
			for (int x = cx0; x < cx1; ++x) {
				const double dx = x + 0.5 - mx, dy = y + 0.5 - my;
				const double u = (dx * c + dy * s + dispW * 0.5) / dispW * lv.w - 0.5;
				const double v = (-dx * s + dy * c + dispH * 0.5) / dispH * lv.h - 0.5;
				if (u < -0.5 || u > lv.w - 0.5 || v < -0.5 || v > lv.h - 0.5)
					continue;
				const double fu = u < 0 ? 0 : u > lv.w - 1 ? lv.w - 1 : u, fv = v < 0 ? 0 : v > lv.h - 1 ? lv.h - 1 : v;
				const int ix = static_cast<int>(fu), iy = static_cast<int>(fv);
				const int wx = static_cast<int>((fu - ix) * 256), wy = static_cast<int>((fv - iy) * 256);
				const uint32_t* r0 = &lv.px[static_cast<size_t>(iy) * lv.w];
				const uint32_t* r1 = iy + 1 < lv.h ? r0 + lv.w : r0;
				const int ix1 = ix + 1 < lv.w ? ix + 1 : ix;
				int ch[4];
				for (int k = 0, sh = 24; sh >= 0; sh -= 8, ++k) {
					const int p = (r0[ix] >> sh) & 255, q = (r0[ix1] >> sh) & 255;
					const int d = (r1[ix] >> sh) & 255, e = (r1[ix1] >> sh) & 255;
					const int top = p * 256 + (q - p) * wx, bottom = d * 256 + (e - d) * wx;
					ch[k] = (top * 256 + (bottom - top) * wy) >> 16;
				}
				if (adjust && ch[0] > 0) {
					const int al = ch[0];
					const int luma = (ch[1] * 77 + ch[2] * 150 + ch[3] * 29) >> 8;
					for (int k = 1; k < 4; ++k) {
						int t = luma + (((ch[k] - luma) * sat) >> 8);
						t = t < 0 ? 0 : t > al ? al : t;
						ch[k] = al == 255 ? gammaLut[t] : gammaLut[t * 255 / al] * al / 255;
					}
				}
				const int alpha = alphaScale == 255 ? ch[0] : Div255(ch[0] * alphaScale);
				if (alpha == 0)
					continue;
				const int src[4] = {alpha, Div255(ch[1] * alpha), Div255(ch[2] * alpha), Div255(ch[3] * alpha)};
				const uint32_t under = row[x];
				uint32_t result = 0;
				for (int k = 0, sh = 24; sh >= 0; sh -= 8, ++k) {
					const int t = src[k] + Div255(static_cast<int>((under >> sh) & 255) * (255 - alpha));
					result |= static_cast<uint32_t>(t > 255 ? 255 : t) << sh;
				}
				row[x] = result;
			}
		}
		});
		return;
	}
	// Per column and row: the two texels to blend and the weight (0-256) of
	// the second, or -1 outside the image.
	std::vector<int> cx(cx1 - cx0), cw(cx1 - cx0);
	for (int x = cx0; x < cx1; ++x) {
		const double u = (x + 0.5 - x0) / dispW * lv.w - 0.5;
		int& ix = cx[x - cx0];
		if (u < -0.5 || u > lv.w - 0.5) { ix = -1; continue; }
		const double fu = u < 0 ? 0 : u > lv.w - 1 ? lv.w - 1 : u;
		ix = static_cast<int>(fu);
		cw[x - cx0] = static_cast<int>((fu - ix) * 256);
	}
	uint32_t* out = reinterpret_cast<uint32_t*>(dst.bits);
	ParallelRows(cy0, cy1, [&](int ya, int yb) {
	for (int y = ya; y < yb; ++y) {
		const double v = (y + 0.5 - y0) / dispH * lv.h - 0.5;
		if (v < -0.5 || v > lv.h - 0.5)
			continue;
		const double fv = v < 0 ? 0 : v > lv.h - 1 ? lv.h - 1 : v;
		const int iy = static_cast<int>(fv), wy = static_cast<int>((fv - iy) * 256);
		const uint32_t* r0 = &lv.px[static_cast<size_t>(iy) * lv.w];
		const uint32_t* r1 = iy + 1 < lv.h ? r0 + lv.w : r0;
		uint32_t* row = out + static_cast<size_t>(y) * dst.w;
		for (int x = cx0; x < cx1; ++x) {
			const int ix = cx[x - cx0];
			if (ix < 0)
				continue;
			const int ix1 = ix + 1 < lv.w ? ix + 1 : ix;
			const int wx = cw[x - cx0];
			int ch[4];
			for (int k = 0, c = 24; c >= 0; c -= 8, ++k) {
				const int a = (r0[ix] >> c) & 255, b = (r0[ix1] >> c) & 255;
				const int d = (r1[ix] >> c) & 255, e = (r1[ix1] >> c) & 255;
				const int top = a * 256 + (b - a) * wx, bottom = d * 256 + (e - d) * wx;
				ch[k] = (top * 256 + (bottom - top) * wy) >> 16;
			}
			if (adjust && ch[0] > 0) {
				const int a = ch[0];
				const int luma = (ch[1] * 77 + ch[2] * 150 + ch[3] * 29) >> 8;
				for (int k = 1; k < 4; ++k) {
					int v = luma + (((ch[k] - luma) * sat) >> 8);
					v = v < 0 ? 0 : v > a ? a : v;
					ch[k] = a == 255 ? gammaLut[v] : gammaLut[v * 255 / a] * a / 255;
				}
			}
			const int alpha = alphaScale == 255 ? ch[0] : Div255(ch[0] * alphaScale);
			if (alpha == 0)
				continue;
			if (alpha == 255) {
				row[x] = 0xFF000000u | static_cast<uint32_t>(ch[1]) << 16 | static_cast<uint32_t>(ch[2]) << 8 | static_cast<uint32_t>(ch[3]);
				continue;
			}
			const int sr = Div255(ch[1] * alpha), sg = Div255(ch[2] * alpha), sb = Div255(ch[3] * alpha);
			// Over what is there already (premultiplied).
			const uint32_t under = row[x];
			if (!under) {
				row[x] = static_cast<uint32_t>(alpha) << 24 | static_cast<uint32_t>(sr) << 16 | static_cast<uint32_t>(sg) << 8 | static_cast<uint32_t>(sb);
				continue;
			}
			const int src[4] = {alpha, sr, sg, sb};
			uint32_t result = 0;
			for (int k = 0, c = 24; c >= 0; c -= 8, ++k) {
				const int v = src[k] + Div255(static_cast<int>((under >> c) & 255) * (255 - alpha));
				result |= static_cast<uint32_t>(v > 255 ? 255 : v) << c;
			}
			row[x] = result;
		}
	}
	});
}

static void FillRect(Buffer32& b, int x0, int y0, int x1, int y1, uint32_t argb)
{
	x0 = std::max(x0, 0);
	y0 = std::max(y0, 0);
	x1 = std::min(x1, b.w);
	y1 = std::min(y1, b.h);
	for (int y = y0; y < y1; ++y) {
		uint32_t* row = reinterpret_cast<uint32_t*>(b.bits) + static_cast<size_t>(y) * b.w;
		for (int x = x0; x < x1; ++x)
			row[x] = argb;
	}
}

static void ImageOp(std::vector<DrawOp>& ops, const std::vector<Level>& levels, double ix, double iy, double iw, double ih,
	int cx0, int cy0, int cx1, int cy1, int alpha, double rot = 0)
{
	DrawOp o;
	o.image = true;
	o.levels = &levels;
	o.ix = ix;
	o.iy = iy;
	o.iw = iw;
	o.ih = ih;
	o.rot = rot;
	o.x0 = cx0;
	o.y0 = cy0;
	o.x1 = cx1;
	o.y1 = cy1;
	o.alpha = alpha;
	ops.push_back(o);
}

// Runs drawing steps on the CPU.
static void RunOps(Buffer32& b, const std::vector<DrawOp>& ops)
{
	for (const DrawOp& o : ops)
		if (o.image)
			DrawLevels(b, *o.levels, o.ix, o.iy, o.iw, o.ih, o.x0, o.y0, o.x1, o.y1, o.alpha, o.rot);
		else
			FillRect(b, o.x0, o.y0, o.x1, o.y1, o.argb);
}

// One view for a panel cell: the canvas as Classic would show it (that
// view's image placed by the camera) on a w x h overlay, and how many screen
// pixels it shows per pixel of the image.
struct PanelCell {
	const std::vector<Level>* levels = nullptr;
	double ix = 0, iy = 0, iw = 0, ih = 0, rot = 0, mag = 0;
};

static PanelCell PlanPanelCell(const OverlayState& st, int slot)
{
	PanelCell c;
	OverlayState vs;
	std::string path;
	if (slot < 0 || !MultiviewLayout(slot, st, vs, path))
		return c;
	const std::vector<Level>* levels = LevelsFor(path);
	if (!levels || !ImageRectFor(vs, (*levels)[0].w, (*levels)[0].h, c.ix, c.iy, c.iw, c.ih))
		return c;
	c.levels = levels;
	c.rot = vs.imgRot;
	c.mag = c.iw / (*levels)[0].w;
	return c;
}

// The panel's cells show the images at Classic's scale (build 191: fitted
// into the cell they showed smaller), less Zoom Out (build 222: a fixed
// share of the canvas's zoom, so they still follow it). Build 193 zoomed them
// out past 2.5 image pixels a screen pixel, which lost the zoom: wrong,
// taken out.
static double PanelScale(const PanelCell*, int)
{
	return 100.0 / gCellZoomOut;
}

// Draws a planned view into a cell at scale s about the middle of the part
// of the viewport beside the panel (where the model is worked on: the panel
// covers the rest), which goes to the cell's middle, so the model centred
// there has its reference centred in the cell.
static void DrawPanelCell(const PanelCell& c, double s, int w, int h, int x0, int y0, int cw, int ch, std::vector<DrawOp>& ops)
{
	FillOp(ops, x0, y0, x0 + cw, y0 + ch, 0xFF181818u);
	if (!c.levels)
		return;
	int vx0, vy0, vx1, vy1, px, py, pw, ph;
	ViewportRect(w, h, vx0, vy0, vx1, vy1);
	PanelRect(w, h, px, py, pw, ph);
	if (gPanelLeft)
		vx0 = px + pw;
	else
		vx1 = px;
	if (vx1 - vx0 < 1 || vy1 - vy0 < 1)
		return;
	const double ox = x0 + cw * 0.5 - (vx0 + vx1) * 0.5 * s, oy = y0 + ch * 0.5 - (vy0 + vy1) * 0.5 * s;
	ImageOp(ops, *c.levels, ox + c.ix * s, oy + c.iy * s, c.iw * s, c.ih * s, x0, y0, x0 + cw, y0 + ch, 255, c.rot);
}

// Builds gRefLayer (premultiplied, overlay pixels): what shows over the empty
// canvas (Classic: the reference, transparent black elsewhere; PureRef: the
// background colour, and the panel, which ComposeRows shows over the model
// too). Returns false if the overlay is off.
static bool BuildRefLayer(const OverlayState& st)
{
	if (!st.visible || st.docW < 1 || st.docH < 1)
		return false;
	const int w = static_cast<int>(st.docW * st.pixelsPerDoc + 0.5);
	const int h = static_cast<int>(st.docH * st.pixelsPerDoc + 0.5);
	if (!gRefLayer.Resize(w, h))
		return false;
	const std::vector<Level>* levels = LevelsFor(gOverlayPath);
	gImgW = levels ? (*levels)[0].w : 0;
	gImgH = levels ? (*levels)[0].h : 0;
	std::vector<DrawOp> ops;
	if (gMode == 1) {
		const uint32_t g = static_cast<uint32_t>(gBackGrey & 255);
		FillOp(ops, 0, 0, w, h, 0xFF000000u | g << 16 | g << 8 | g);
		int px, py, pw, ph;
		PanelRect(w, h, px, py, pw, ph);
		if (gMulti) {
			// The upper image's view above the lower's (JEF >
			// Upper Image and Lower Image).
			const int hh = ph / 2;
			// Both cells from one reading of the rotation: each read its own,
			// and a turn's step between them put the two at different angles
			// (build 217; one reading from build 218).
			gAxesHold = true;
			gAxesHeldSet = false;
			const PanelCell cells[2] = {PlanPanelCell(st, gMultiA), PlanPanelCell(st, gMultiB)};
			gAxesHold = false;
			const double s = PanelScale(cells, 2);
			DrawPanelCell(cells[0], s, w, h, px, py, pw, hh, ops);
			DrawPanelCell(cells[1], s, w, h, px, py + hh, pw, ph - hh, ops);
			FillOp(ops, px, py + hh - 1, px + pw, py + hh + 1, 0xFF505050u);
		} else {
			gAxesHold = true;
			gAxesHeldSet = false;
			const PanelCell cell = PlanPanelCell(st, ActiveViewSlot());
			gAxesHold = false;
			DrawPanelCell(cell, PanelScale(&cell, 1), w, h, px, py, pw, ph, ops);
		}
	} else {
		// Classic. No image (none for this view): the document's background shows.
		FillOp(ops, 0, 0, w, h, 0);
		double x0, y0, dispW, dispH;
		if (levels && ImageRect(st, x0, y0, dispW, dispH))
			ImageOp(ops, *levels, x0, y0, dispW, dispH, 0, 0, w, h, st.alpha, st.imgRot);
	}
	RunOps(gRefLayer, ops);
	return true;
}

// Runs fn(y0, y1) over rows y0 to y1 in bands, one per core (up to 8), and
// waits: the overlay's per-pixel work, so a frame takes a fraction of the
// time on one core. The runtime's worker threads stay between frames.
template <typename Fn>
static void ParallelRows(int y0, int y1, const Fn& fn)
{
	static const int cores = std::max(1, std::min(8, static_cast<int>(std::thread::hardware_concurrency())));
	const int bands = std::min(cores, std::max(1, (y1 - y0) / 64));
	if (bands <= 1) {
		fn(y0, y1);
		return;
	}
	concurrency::parallel_for(0, bands, [&](int b) { fn(y0 + (y1 - y0) * b / bands, y0 + (y1 - y0) * (b + 1) / bands); });
}

static double gAnchorScale = 0;  // TransformGet scale at ratio 1
// ZBrush's rotation is changing (NativeFollow): what the model's position
// changes by then goes into the offset, and the image keeps its size.
static bool gTurning = false;

static bool Turning()
{
	return gTurning;
}

// The image's size follows ZBrush's zoom exactly: r is ZBrush's own camera
// scale, read from its memory for the frame being put on screen, so a pan or
// turn that leaves it alone leaves the image alone, and a zoom changes both
// by the same amount on the same frame. fix stays as it is (it carries a
// placement's size from before a view was lined up, AdjustNow bakes it in).
// Builds up to 278 still held the size through drags, a guard from when the
// zoom was read through ZScript: a zoom drag froze the image, then jumped it
// to catch up, and the image shook as you zoomed.


// ---------------------------------------------------------------------------
// Views: a reference image per snapped view (slots 0-5, in the Image Plane
// plugin's order Front, Back, Right, Left, Top, Bottom). Slot 6 is the plain
// anchor (Load Image + Anchor), used while no view has an image.
//
// ZBrush rotates the model about a pivot that is not its TransformGet
// position: rotating leaves that position unchanged (nav_log: rotation drags
// start and end at the same x, y) but the model moves on screen. Snapped back
// to a view, the model is shifted while ZBrush's position says it is not, so
// the shift cannot be read, only seen. Each view keeps the model's
// silhouette as it was lined up with the image (its mask, in image space);
// when the view is snapped to again, the current silhouette is matched
// against it and the difference becomes the offset.
// ---------------------------------------------------------------------------
static const int kViewSlots = 7, kDefaultView = 6;

// Each view's rotation as ZBrush keeps it (RotCode of the matrix). Front
// (identity), Left and Right were read from ZBrush (nav_log: Left
// [0 0 -1; 0 1 0; 1 0 0]); Back, Top and Bottom follow from them.
static const int kViewCodes[6] = {16484, 3360, 9202, 10642, 11786, 7898};  // Front Back Right Left Top Bottom

struct View {
	bool used = false;
	double rx = 0, ry = 0, rz = 0, scale = 0, ax = 0, ay = 0;
	double imgSX = 1, imgSY = 1, imgX = 0, imgY = 0, imgRot = 0;  // Adjust Image
	// The view's rotation matrices as read from ZBrush's memory (it keeps a
	// few copies, not all laid out alike), each packed by RotCode.
	std::vector<int> codes;
	std::string path;
	// Silhouette in image space: 0 not seen, 1 background, 2 model.
	std::vector<unsigned char> mask;
	int gw = 0, gh = 0;
	double cell = 0, u0 = 0, v0 = 0;
};
static View gViews[kViewSlots];
static bool gViewsLoaded = false;
static int gActiveView = -1;
static bool gViewAway = true;
// Pending silhouette work for the overlay thread: 1 record, 2 match.
static int gViewJob = 0, gViewJobSlot = -1;
static DWORD gViewJobAt = 0, gViewSettledAt = 0;
static double gViewLastCount = -1;
static double gViewScore = -1, gViewShiftX = 0, gViewShiftY = 0;
static DWORD gLastFrameAt = 0;  // when the overlay last composited a new capture

static std::wstring ViewsPath()
{
	const std::wstring folder = ProjectFolder();
	if (gProjectDir.empty())
		return folder + L"views.txt";
	// A project from before build 266 has project.jref: renamed on first use.
	const std::wstring path = folder + L"project.jef";
	if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
		MoveFileW((folder + L"project.jref").c_str(), path.c_str());
	return path;
}

static std::wstring MaskPath(int i)
{
	wchar_t name[32];
	// (view%d_mask.bin: before build 83, with the interface in it;
	// view%d_outline.bin: before build 204, with palettes and tooltips
	// refreshed into it)
	swprintf(name, 32, L"view%d_shape.bin", i);
	return ProjectFolder() + name;
}

static void SaveViews()
{
	FILE* f = _wfopen(ViewsPath().c_str(), L"wb");
	if (!f)
		return;
	for (int i = 0; i < kViewSlots; ++i) {
		const View& v = gViews[i];
		std::string codes;
		for (int c : v.codes)
			codes += (codes.empty() ? "" : ",") + std::to_string(c);
		// The image's turn after the codes (build 191; older builds stop
		// reading the codes there and still find the path after the bar).
		fprintf(f, "%d %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %s %.6f|%s\n", v.used ? 1 : 0, v.rx, v.ry, v.rz, v.scale,
			v.ax, v.ay, v.imgSX, v.imgSY, v.imgX, v.imgY, codes.empty() ? "-1" : codes.c_str(), v.imgRot, v.path.c_str());
	}
	fclose(f);
}

static void SaveMask(int i)
{
	const View& v = gViews[i];
	if (v.mask.empty()) {
		_wremove(MaskPath(i).c_str());
		return;
	}
	if (FILE* f = _wfopen(MaskPath(i).c_str(), L"wb")) {
		fprintf(f, "%d %d %.6f %.6f %.6f\n", v.gw, v.gh, v.cell, v.u0, v.v0);
		fwrite(v.mask.data(), 1, v.mask.size(), f);
		fclose(f);
	}
}

static void LoadMask(int i)
{
	View& v = gViews[i];
	v.mask.clear();
	FILE* f = _wfopen(MaskPath(i).c_str(), L"rb");
	if (!f)
		return;
	if (fscanf(f, "%d %d %lf %lf %lf", &v.gw, &v.gh, &v.cell, &v.u0, &v.v0) == 5 && fgetc(f) == '\n' &&
			v.gw > 0 && v.gh > 0 && v.gw < 4096 && v.gh < 4096) {
		v.mask.resize(static_cast<size_t>(v.gw) * v.gh);
		if (fread(v.mask.data(), 1, v.mask.size(), f) != v.mask.size())
			v.mask.clear();
	}
	fclose(f);
}

static void LoadViews()
{
	if (gViewsLoaded)
		return;
	gViewsLoaded = true;
	if (FILE* f = _wfopen(ViewsPath().c_str(), L"rb")) {
		char line[2400];
		for (int i = 0; i < kViewSlots && fgets(line, sizeof(line), f); ++i) {
			View& v = gViews[i];
			int used = 0;
			char codes[200] = {0};
			v.imgRot = 0;
			const int got = sscanf(line, "%d %lf %lf %lf %lf %lf %lf %lf %lf %lf %lf %199[-0-9,] %lf", &used, &v.rx, &v.ry, &v.rz, &v.scale,
				&v.ax, &v.ay, &v.imgSX, &v.imgSY, &v.imgX, &v.imgY, codes, &v.imgRot);
			if (got < 7)
				continue;
			if (got < 12 || v.imgSX <= 0 || v.imgSY <= 0) {
				v.imgSX = v.imgSY = 1;
				v.imgX = v.imgY = v.imgRot = 0;
				codes[0] = 0;
			}
			if (!(fabs(v.imgRot) <= 360))
				v.imgRot = 0;
			v.codes.clear();
			for (char* t = strtok(codes, ","); t; t = strtok(nullptr, ","))
				if (atoi(t) >= 0)
					v.codes.push_back(atoi(t));
			v.used = used != 0;
			const char* bar = strchr(line, '|');
			v.path = bar ? bar + 1 : "";
			while (!v.path.empty() && (v.path.back() == '\n' || v.path.back() == '\r'))
				v.path.pop_back();
			LoadMask(i);
		}
		fclose(f);
	} else {
		// First run with views: the plain anchor from anchor.txt and the
		// image from reference_path.txt.
		View& d = gViews[kDefaultView];
		if (FILE* a = _wfopen(AnchorPath().c_str(), L"rb")) {
			d.used = fscanf(a, "%lf %lf %lf %lf %lf %lf", &d.scale, &d.ax, &d.ay, &d.rx, &d.ry, &d.rz) == 6 && d.scale > 0;
			fclose(a);
		}
		if (FILE* c = _wfopen(ConfigPath().c_str(), L"rb")) {
			char buf[2048] = {0};
			buf[fread(buf, 1, sizeof(buf) - 1, c)] = 0;
			fclose(c);
			d.path = buf;
		}
	}
}

// Anchor or Load Image changed the plain anchor (slot 6).
static void ViewsDefaultChanged(const double* anchor, const char* imagePath)
{
	LoadViews();
	View& d = gViews[kDefaultView];
	if (anchor) {
		d.used = anchor[0] > 0;
		d.scale = anchor[0];
		d.ax = anchor[1];
		d.ay = anchor[2];
		d.rx = anchor[3];
		d.ry = anchor[4];
		d.rz = anchor[5];
		d.mask.clear();
		SaveMask(kDefaultView);
	}
	if (imagePath)
		d.path = imagePath;
	SaveViews();
}

static double AngleDiff(double a, double b)
{
	double d = fmod(fabs(a - b), 360.0);
	return d > 180 ? 360 - d : d;
}

static bool SameRotation(const View& v, double rx, double ry, double rz)
{
	return AngleDiff(v.rx, rx) + AngleDiff(v.ry, ry) + AngleDiff(v.rz, rz) < 1;
}

static bool AnyViewImage()
{
	for (int i = 0; i < kDefaultView; ++i)
		if (gViews[i].used)
			return true;
	return false;
}

// The slot whose rotation this is, or -1.
static int MatchView(double rx, double ry, double rz)
{
	LoadViews();
	for (int i = 0; i < kDefaultView; ++i)
		if (gViews[i].used && SameRotation(gViews[i], rx, ry, rz))
			return i;
	return -1;
}

static void WriteReferencePath(const std::string& path)
{
	if (FILE* f = _wfopen(ConfigPath().c_str(), L"wb")) {
		fwrite(path.data(), 1, path.size(), f);
		fclose(f);
	}
}

static void ViewLog(const char* what, int slot)
{
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu view %s slot %d score %.3f shift %.2f %.2f offset %.2f %.2f\n", GetTickCount(), what, slot,
			gViewScore, gViewShiftX, gViewShiftY, gOverlay.offX, gOverlay.offY);
		fclose(f);
	}
}

// Queues recording (1) or matching (2) the silhouette for a slot. Only
// while the overlay is showing (it is what sees the model).
static void QueueViewJob(int job, int slot)
{
	if (!gOverlayWnd || !gOverlay.visible)
		return;
	gViewJob = job;
	gViewJobSlot = slot;
	gViewJobAt = GetTickCount();
	gViewSettledAt = gViewJobAt;
	gViewLastCount = -1;
}

// Makes a slot the shown one: its image and anchor, offset cleared, then
// its silhouette matched (or recorded, the first time). Call with the lock.
static void ActivateView(int slot)
{
	View& v = gViews[slot];
	if (slot != gActiveView || gOverlayPath != v.path) {
		gOverlayPath = v.path;
		WriteReferencePath(v.path);  // for the canvas fill (Overlay Off)
		gRedrawPending = true;
	}
	gActiveView = slot;
	gViewAway = false;
	gAnchorScale = v.scale;
	gOverlay.ax = v.ax;
	gOverlay.ay = v.ay;
	gOverlay.imgSX = v.imgSX;
	gOverlay.imgSY = v.imgSY;
	gOverlay.imgX = v.imgX;
	gOverlay.imgY = v.imgY;
	gOverlay.imgRot = v.imgRot;
	gOverlay.offX = gOverlay.offY = 0;
	gOverlay.fix = 1;
	QueueViewJob(v.mask.empty() ? 1 : 2, slot);
	ViewLog(v.mask.empty() ? "activate (record)" : "activate (match)", slot);
}

// Adjust Image finished a drag: the showing view keeps the image's new size
// and place. Caller holds the lock.
static AdjustState CanonicalAdjustment(const OverlayState& frame, const AdjustState& a)
{
	return {a.sx*frame.fix, a.sy*frame.fix,
		frame.ax+frame.fix*(frame.docW*.5+a.x-frame.ax-frame.offX)-frame.docW*.5,
		frame.ay+frame.fix*(frame.docH*.5+a.y-frame.ay-frame.offY)-frame.docH*.5, a.rot};
}

static void SaveAdjustToView()
{
	if (gActiveView < 0 || gActiveView >= kViewSlots)
		return;
	// The displayed adjustment can include a temporary turn/pan frame.
	// Store it in the snapped view's frame, which ActivateView restores.
	// Rebase the live image and its undo history together: this preserves
	// every displayed pixel now and when the same view is snapped to later.
	if (!gViewAway && gOverlay.fix>0 && (gOverlay.offX!=0 || gOverlay.offY!=0 || gOverlay.fix!=1)) {
		const auto frame=gOverlay;
		AdjustApply(CanonicalAdjustment(frame,AdjustNow()));
		if (gAdjustUndoView==gActiveView) {
			for(auto& a:gAdjustUndo) a=CanonicalAdjustment(frame,a);
			for(auto& a:gAdjustRedo) a=CanonicalAdjustment(frame,a);
		}
		gOverlay.offX=gOverlay.offY=0; gOverlay.fix=1;
		gRedrawPending=true;
		if(FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
			fprintf(f,"%lu image placement rebased to view %d: temporary offset %.3f %.3f scale %.6f; saved width %.6f height %.6f x %.3f y %.3f turn %.3f\n",
				GetTickCount(),gActiveView,frame.offX,frame.offY,frame.fix,gOverlay.imgSX,gOverlay.imgSY,gOverlay.imgX,gOverlay.imgY,gOverlay.imgRot);
			fclose(f);
		}
	}
	View& v = gViews[gActiveView];
	v.imgSX = gOverlay.imgSX;
	v.imgSY = gOverlay.imgSY;
	v.imgX = gOverlay.imgX;
	v.imgY = gOverlay.imgY;
	v.imgRot = gOverlay.imgRot;
	SaveViews();
	ViewLog("adjusted", gActiveView);
}

// Snapped to a view that has no image: nothing is shown (black) until a view
// with one is snapped to. Caller holds the lock.
static void BlankView()
{
	gActiveView = -2;
	gViewAway = true;
	gViewJob = 0;
	gOverlayPath.clear();
	gOverlay.imgSX = gOverlay.imgSY = 1;
	gOverlay.imgX = gOverlay.imgY = gOverlay.imgRot = 0;
	gOverlay.offX = gOverlay.offY = 0;
	gOverlay.fix = 1;
	gRedrawPending = true;
	ViewLog("snapped to a view without an image: cleared", -2);
}

static int ActiveViewSlot()
{
	return gActiveView;
}

static bool ViewLayout(int slot, const OverlayState& st, OverlayState& out, std::string& path)
{
	if (slot < 0 || slot >= kDefaultView || !gViews[slot].used || gViews[slot].scale <= 0)
		return false;
	const View& v = gViews[slot];
	out = st;
	if (gAnchorScale > 0)
		out.ratio = st.ratio * gAnchorScale / v.scale;
	out.ax = v.ax;
	out.ay = v.ay;
	out.imgSX = v.imgSX;
	out.imgSY = v.imgSY;
	out.imgX = v.imgX;
	out.imgY = v.imgY;
	out.imgRot = v.imgRot;
	if (slot != gActiveView) {
		out.offX = out.offY = 0;
		out.fix = 1;
	}
	path = v.path;
	return true;
}

// The model's extent in a view's silhouette (image space): its bounds, and
// per grid row and column the first and last model cell (-1 if none).
struct MaskExtent {
	const unsigned char* data = nullptr;
	size_t size = 0;
	unsigned sum = 0;
	bool ok = false;
	int i0 = 0, i1 = 0, j0 = 0, j1 = 0;
	std::vector<int> rowMin, rowMax, colMin, colMax;
	std::vector<unsigned char> clean;  // the silhouette without straight structures
	int removed = 0;
};
static MaskExtent gExtents[kViewSlots];

// A silhouette as recorded holds everything ZBrush drew that is not the
// background: image planes (a frame round the model, edge on; a filled block
// face on) and the floor line, all straight and spanning the whole extent
// (nav_log dumps, build 123: the Left view framed on four sides, every 3D
// track hitting the frame 3% in). Removed: a run of columns (then rows), each
// one unbroken over 60% of the extent with the same ends, with background
// beside the run on one side and at most 60% model on the other. A
// creature's columns end at different rows from their neighbours and have
// model beside them.
static int RemoveStraight(std::vector<unsigned char>& m, int gw, int gh, bool cols)
{
	const int n = cols ? gw : gh, len = cols ? gh : gw;
	auto at = [&](int line, int k) -> unsigned char& {
		return cols ? m[static_cast<size_t>(k) * gw + line] : m[static_cast<size_t>(line) * gw + k];
	};
	// The extent across the lines.
	int lo = len, hi = -1;
	for (int line = 0; line < n; ++line)
		for (int k = 0; k < len; ++k)
			if (at(line, k) == 2) { lo = std::min(lo, k); hi = std::max(hi, k); }
	if (hi <= lo)
		return 0;
	// 60%: the side plane's edge in the dumps runs 70% of the height.
	const int need = static_cast<int>((hi - lo + 1) * 0.6);
	// Each line's longest unbroken model run.
	std::vector<int> a(n, -1), b(n, -1);
	for (int line = 0; line < n; ++line) {
		int start = -1;
		for (int k = 0; k <= len; ++k) {
			const bool on = k < len && at(line, k) == 2;
			if (on && start < 0)
				start = k;
			if (!on && start >= 0) {
				if (k - start > b[line] - a[line] + 1 || a[line] < 0) { a[line] = start; b[line] = k - 1; }
				start = -1;
			}
		}
	}
	auto straight = [&](int line) { return line >= 0 && line < n && a[line] >= 0 && b[line] - a[line] + 1 >= need; };
	int removed = 0;
	for (int line = 0; line < n;) {
		if (!straight(line)) {
			++line;
			continue;
		}
		int end = line;
		while (straight(end + 1) && abs(a[end + 1] - a[line]) <= 2 && abs(b[end + 1] - b[line]) <= 2)
			++end;
		const int from = a[line], to = b[line];
		// (Not limited by width: build 155 kept wide runs as the model, and
		// kept a ZBrush palette strip recorded beside the DeathClaw's arm, the
		// same image columns in Front and Left, cut off at the canvas's edge.)
		// Clear on one side, at most 60% model on the other (the frame's top
		// edge with the head touching it, 52% in the Left dump; a creature's
		// own edge has its body right beside it). Where model is on both sides
		// something crosses the line (the blockout's leg through the frame's
		// bars) and counts on neither; its cells stay.
		auto model = [&](int l, int k) { return l >= 0 && l < n && at(l, k) == 2; };
		auto crossing = [&](int k) { return model(line - 2, k) && model(end + 2, k); };
		int onlyBefore = 0, onlyAfter = 0;
		for (int k = from; k <= to; ++k) {
			const bool b0 = model(line - 2, k), b1 = model(end + 2, k);
			onlyBefore += b0 && !b1;
			onlyAfter += b1 && !b0;
		}
		const double before = static_cast<double>(onlyBefore) / (to - from + 1), after = static_cast<double>(onlyAfter) / (to - from + 1);
		if (std::min(before, after) <= 0.25 && std::max(before, after) <= 0.6) {
			// The line and its own edge (a cell either side of it).
			for (int l = line - 1; l <= end + 1; ++l)
				if (l >= 0 && l < n)
					for (int k = from; k <= to; ++k)
						if (at(l, k) == 2 && !crossing(k)) {
							at(l, k) = 1;
							++removed;
						}
		}
		line = end + 1;
	}
	return removed;
}

static const MaskExtent& ExtentFor(int slot)
{
	const View& v = gViews[slot];
	MaskExtent& e = gExtents[slot];
	unsigned sum = 0;
	for (size_t i = 0; i < v.mask.size(); i += 97)
		sum = sum * 31 + v.mask[i];
	if (e.data == v.mask.data() && e.size == v.mask.size() && e.sum == sum)
		return e;
	e = MaskExtent();
	e.data = v.mask.data();
	e.size = v.mask.size();
	e.sum = sum;
	if (v.gw <= 0 || v.gh <= 0 || v.mask.size() != static_cast<size_t>(v.gw) * v.gh || v.cell <= 0)
		return e;
	// Columns, rows, then both again (the extent shrinks as the frame goes).
	// A model that is itself a box (an early blockout) would go too: under a
	// quarter of it left keeps the silhouette as it was. (Build 124 kept it
	// at over half removed, and the Front view's face-on image plane is
	// about half: nav_log, view 0, 0 cells removed.)
	e.clean = v.mask;
	for (int pass = 0; pass < 2; ++pass) {
		e.removed += RemoveStraight(e.clean, v.gw, v.gh, true);
		e.removed += RemoveStraight(e.clean, v.gw, v.gh, false);
	}
	if (e.removed * 4 > std::count(v.mask.begin(), v.mask.end(), 2) * 3) {
		e.clean = v.mask;
		e.removed = 0;
	}
	e.rowMin.assign(v.gh, -1);
	e.rowMax.assign(v.gh, -1);
	e.colMin.assign(v.gw, -1);
	e.colMax.assign(v.gw, -1);
	e.i0 = v.gw;
	e.j0 = v.gh;
	e.i1 = e.j1 = -1;
	for (int j = 0; j < v.gh; ++j)
		for (int i = 0; i < v.gw; ++i) {
			if (e.clean[static_cast<size_t>(j) * v.gw + i] != 2)
				continue;
			if (e.rowMin[j] < 0) e.rowMin[j] = i;
			e.rowMax[j] = i;
			if (e.colMin[i] < 0) e.colMin[i] = j;
			e.colMax[i] = j;
			e.i0 = std::min(e.i0, i);
			e.i1 = std::max(e.i1, i);
			e.j0 = std::min(e.j0, j);
			e.j1 = std::max(e.j1, j);
		}
	e.ok = e.i1 > e.i0 && e.j1 > e.j0;
	return e;
}

// A view's screen axes in the model's frame, from its rotation (kViewCodes):
// d[0] screen right, d[1] screen down, d[2] towards the camera. (Build 151
// turned the camera to the far side, reading the rows as right, down and
// into the screen; the Left view then showed the tail for the hand. A
// creature facing left in the Left image faces the Front camera this way.)
// ZBrush's rotation copies (and the view codes read from them) hold the
// camera's rotation transposed, with x's couplings the other way: the
// camera's own is S m^T S, S = diag(-1, 1, 1). Snapped Front, Back, Right and
// Left read the same either way, and so did turning about the vertical axis
// alone; tilted, frames from different angles disagreed about where the
// model was (builds 175-177: 34-62% of points impossible between angles;
// build 178's saved frames: 4.5% this way, the outline's noise, against
// 30% as read). Top and Bottom swap.
static void RotFix(const double m[9], double out[9])
{
	static const double s[3] = {-1, 1, 1};
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 3; ++c)
			out[r * 3 + c] = s[r] * m[c * 3 + r] * s[c];
}

static void ViewAxes(int slot, double d[3][3])
{
	int code = kViewCodes[slot];
	double raw[9], m[9];
	for (int i = 0; i < 9; ++i, code /= 3)
		raw[i] = code % 3 - 1;
	RotFix(raw, m);
	for (int c = 0; c < 3; ++c) {
		d[0][c] = m[c];
		d[1][c] = -m[3 + c];
		d[2][c] = m[6 + c];
	}
}

// A view's screen axis a as a model axis: which one (0-2) and its sign.
static void ScreenAxis(const double d[3][3], int a, int& m, double& s)
{
	m = 0;
	s = 0;
	for (int t = 0; t < 3; ++t)
		if (fabs(d[a][t]) > 0.5) { m = t; s = d[a][t]; }
}

// The visible surface at a point of C's view, by the silhouettes: a point is
// the model's only if every other view with a silhouette sees model there
// (the views' visual hull), and what C shows is the first such point from its
// camera. ZBrush's own depth (PixolPick) is documented as broken and is not
// used.
//
// Points are in model units (G): along each model axis, the distance from the
// model's pivot as the canvas shows it at ratio 1. Every view's image is
// placed by its anchor (the pivot's image point) and scale, as Classic places
// it (ViewLayout), so a view's image point is G = s * (img - anchor) * f per
// screen axis, f = gAnchorScale / scale. Builds 137-154 measured points as a
// share of each silhouette's bounds instead, taking a silhouette for the
// whole model; the DeathClaw's were recorded zoomed in, cut off at the
// canvas's edge (the leg, and the head and hands beyond it), so the views
// disagreed about where things were and every ray met the leg's cut edge.
struct ViewFrame {
	const View* v = nullptr;
	int m[2] = {0, 0};  // each screen axis as a model axis, and its sign
	double s[2] = {0, 0};
	double f = 1;
	double anchor[2] = {0, 0};  // with the offset, for the showing view
};

static ViewFrame FrameFor(int slot, double offX, double offY)
{
	ViewFrame fr;
	const View& v = gViews[slot];
	fr.v = &v;
	double d[3][3];
	ViewAxes(slot, d);
	for (int a = 0; a < 2; ++a)
		ScreenAxis(d, a, fr.m[a], fr.s[a]);
	fr.f = gAnchorScale > 0 && v.scale > 0 ? gAnchorScale / v.scale : 1;
	fr.anchor[0] = v.ax + offX;
	fr.anchor[1] = v.ay + offY;
	return fr;
}

// Image point along screen axis a to model units, and back.
static double ToModel(const ViewFrame& fr, int a, double img)
{
	return fr.s[a] * (img - fr.anchor[a]) * fr.f;
}

static double ToImage(const ViewFrame& fr, int a, double g)
{
	return fr.anchor[a] + fr.s[a] * g / fr.f;
}

// A run of cells along screen axis a (lo to hi) in model units, low first.
static void CellsToModel(const ViewFrame& fr, int a, int lo, int hi, double& g0, double& g1)
{
	const double origin = a == 0 ? fr.v->u0 : fr.v->v0;
	const double x = ToModel(fr, a, origin + lo * fr.v->cell), y = ToModel(fr, a, origin + (hi + 1) * fr.v->cell);
	g0 = std::min(x, y);
	g1 = std::max(x, y);
}

static unsigned HashDouble(unsigned h, double x)
{
	unsigned long long b;
	memcpy(&b, &x, sizeof b);
	return h * 31 + static_cast<unsigned>(b ^ (b >> 32));
}

// The views C's rays are cast against, set up once per layout.
struct HullSet {
	struct Hull { ViewFrame fr; const unsigned char* mask; };
	Hull hulls[kViewSlots];
	int nh = 0;
	int md = 0;  // C's camera axis as a model axis, and its sign
	double sd = 0;
	double dLo = 0, dHi = 0;  // the depths the hull views saw model at
	unsigned sum = 0;  // the silhouettes and anchors it was made from
};

static void BuildHulls(int c, HullSet& hs)
{
	double dc[3][3];
	ViewAxes(c, dc);
	ScreenAxis(dc, 2, hs.md, hs.sd);
	const int md = hs.md;
	int nh = 0;
	hs.sum = HashDouble(static_cast<unsigned>(c), gAnchorScale);
	bool any = false;
	for (int w = 0; w < kDefaultView; ++w) {
		if (w == c || !gViews[w].used)
			continue;
		const MaskExtent& e = ExtentFor(w);
		hs.sum = hs.sum * 31 + e.sum + static_cast<unsigned>(e.size) * 7 + w;
		hs.sum = HashDouble(HashDouble(HashDouble(hs.sum, gViews[w].ax), gViews[w].ay), gViews[w].scale);
		if (!e.ok)
			continue;
		HullSet::Hull h;
		h.fr = FrameFor(w, 0, 0);
		h.mask = e.clean.data();
		const int ad = h.fr.m[0] == md ? 0 : h.fr.m[1] == md ? 1 : -1;
		if (ad < 0)
			continue;
		double g0, g1;
		CellsToModel(h.fr, ad, ad == 0 ? e.i0 : e.j0, ad == 0 ? e.i1 : e.j1, g0, g1);
		hs.dLo = any ? std::min(hs.dLo, g0) : g0;
		hs.dHi = any ? std::max(hs.dHi, g1) : g1;
		any = true;
		hs.hulls[nh++] = h;
	}
	hs.nh = nh;
}

// The run of model through cell (i, j) of a silhouette along one image axis
// (along 0 across, 1 down), and how far the model under that run reaches the
// other way (lo to hi, in cells): from a leg, down to the foot; from the
// hand, down to the claw tips.
static void RunReach(const unsigned char* mask, int gw, int gh, int i, int j, int along, int& lo, int& hi)
{
	auto at = [&](int p, int q) {
		const int x = along == 0 ? p : q, y = along == 0 ? q : p;
		return x >= 0 && y >= 0 && x < gw && y < gh && mask[static_cast<size_t>(y) * gw + x] == 2;
	};
	const int n = along == 0 ? gw : gh, nq = along == 0 ? gh : gw;
	const int p0 = along == 0 ? i : j, q0 = along == 0 ? j : i;
	int a = p0, b = p0;
	while (a > 0 && at(a - 1, q0))
		--a;
	while (b < n - 1 && at(b + 1, q0))
		++b;
	const int stride = std::max(1, (b - a) / 16);
	auto any = [&](int q) {
		for (int p = a; p <= b; p += stride)
			if (at(p, q))
				return true;
		return at(b, q);
	};
	lo = hi = q0;
	while (lo > 0 && any(lo - 1))
		--lo;
	while (hi < nq - 1 && any(hi + 1))
		++hi;
}

// A hull view's screen axis that is not C's depth: the model axis it shares
// with C's screen.
static int SharedAxis(const HullSet& hs, const HullSet::Hull& h)
{
	return h.fr.m[0] == hs.md ? 1 : 0;
}

// The ray at g[] (model units; C's two screen axes come in, the depth along
// its camera axis goes out, and back is where the ray leaves the model
// again: the far side of the part it hit).
// Two silhouettes make phantoms: looking at the crotch from the front, the
// Left silhouette's row there holds the hand, in front of the legs, so the
// ray down the leg is inside both silhouettes at the hand's depth (build
// 152 showed the hand for the crotch). With want (per hull view, the reach
// of the part C shows along the axis the two share, from RunReach in C), each
// solid stretch of the ray is checked against the part it is in in the hull
// view: the leg reaches the foot in both, the hand stops at the claws. A
// later stretch is taken when it matches clearly better (by a tenth of the
// depth seen). False when no view sees across C's depth or the ray misses.
static bool CastHull(const HullSet& hs, double g[3], double& back, const double (*want)[2] = nullptr)
{
	const int md = hs.md, nh = hs.nh;
	const double sd = hs.sd, range = hs.dHi - hs.dLo;
	if (!nh || range <= 0)
		return false;
	auto at = [&](int k) { return sd > 0 ? hs.dHi - k * range / 200 : hs.dLo + k * range / 200; };
	auto cellOf = [&](const HullSet::Hull& h, int cell[2]) {
		for (int a = 0; a < 2; ++a) {
			const double img = ToImage(h.fr, a, g[h.fr.m[a]]);
			cell[a] = static_cast<int>(floor((img - (a == 0 ? h.fr.v->u0 : h.fr.v->v0)) / h.fr.v->cell));
		}
	};
	// How far the stretch entered at k is from the part C shows.
	auto mismatch = [&](int k) {
		g[md] = at(k);
		double off = 0;
		for (int t = 0; t < nh; ++t) {
			const HullSet::Hull& h = hs.hulls[t];
			const int ao = SharedAxis(hs, h);
			int cell[2], lo, hi;
			cellOf(h, cell);
			RunReach(h.mask, h.fr.v->gw, h.fr.v->gh, cell[0], cell[1], 1 - ao, lo, hi);
			double gl, gh;
			CellsToModel(h.fr, ao, lo, hi, gl, gh);
			off += fabs(gl - want[t][0]) + fabs(gh - want[t][1]);
		}
		return off;
	};
	// From the camera's side inwards, in steps of half a percent.
	int entered = -1, bestIn = -1, bestOut = -1;
	double bestOff = 0;
	for (int k = 0; k <= 200; ++k) {
		g[md] = at(k);
		bool inside = true;
		for (int t = 0; t < nh && inside; ++t) {
			const HullSet::Hull& h = hs.hulls[t];
			int cell[2];
			cellOf(h, cell);
			inside = cell[0] >= 0 && cell[1] >= 0 && cell[0] < h.fr.v->gw && cell[1] < h.fr.v->gh &&
				h.mask[static_cast<size_t>(cell[1]) * h.fr.v->gw + cell[0]] == 2;
		}
		if (inside && entered < 0)
			entered = k;
		if (entered >= 0 && (!inside || k == 200)) {
			const int out = inside ? k : k - 1;
			if (!want) {
				bestIn = entered;
				bestOut = out;
				break;
			}
			const double off = mismatch(entered);
			if (bestIn < 0 || off < bestOff - 0.1 * range) {
				bestIn = entered;
				bestOut = out;
				bestOff = off;
			}
			entered = -1;
		}
	}
	if (bestIn < 0)
		return false;
	back = at(bestOut);
	g[md] = at(bestIn);
	return true;
}

// The depth of the surface round the middle of C's viewport, in model units
// along C's camera axis: the surface behind each silhouette cell within reach of
// the middle, averaged with weights falling smoothly to nothing at the reach.
// One ray at the middle (builds 137-148) flipped between the surface and the
// band's middle whenever the middle crossed a gap between fingers or the
// outline: half the model in the side view, several times a second panning
// across the hand. The cells are fixed on the model (every step-th cell of
// C's grid), so moving the camera only shifts their weights and the depth
// moves smoothly. Each cell's depth is kept until a silhouette changes.
// back is the far side of the parts hit, averaged the same way. False when
// no surface is within reach; samples is how many were.
static bool SurfaceDepth(int c, const ViewFrame& cf, const double centreC[2], double reach, double& depth, double& back, int& samples)
{
	samples = 0;
	const View& cv = gViews[c];
	const MaskExtent& ce = ExtentFor(c);
	if (!ce.ok || reach <= 0 || cv.cell <= 0)
		return false;
	static HullSet hs;
	BuildHulls(c, hs);
	if (!hs.nh)
		return false;
	// Per cell of C's grid, the near and far side; NaN not cast yet, -1e30
	// missed. Kept while the silhouettes and C's placement stay.
	static std::vector<float> cache;
	static unsigned cacheSum = 0;
	const unsigned key = HashDouble(HashDouble(HashDouble(hs.sum, cf.anchor[0]), cf.anchor[1]), cf.f);
	const size_t n = static_cast<size_t>(cv.gw) * cv.gh;
	if (cacheSum != key || cache.size() != n * 2) {
		cache.assign(n * 2, NAN);
		cacheSum = key;
	}
	const int* m = cf.m;
	// Reach in cells; about 25 cells across it whatever the zoom.
	const double r = reach / cv.cell;
	int step = 1;
	while (r / step > 12)
		step *= 2;
	const double ci = (centreC[0] - cv.u0) / cv.cell - 0.5, cj = (centreC[1] - cv.v0) / cv.cell - 0.5;
	const int i0 = std::max(0, static_cast<int>(ceil((ci - r) / step)) * step), i1 = std::min(cv.gw - 1, static_cast<int>(floor(ci + r)));
	const int j0 = std::max(0, static_cast<int>(ceil((cj - r) / step)) * step), j1 = std::min(cv.gh - 1, static_cast<int>(floor(cj + r)));
	double sum = 0, sumBack = 0, weights = 0;
	for (int j = j0; j <= j1; j += step)
		for (int i = i0; i <= i1; i += step) {
			const double d2 = ((i - ci) * (i - ci) + (j - cj) * (j - cj)) / (r * r);
			const size_t at = static_cast<size_t>(j) * cv.gw + i;
			if (d2 >= 1 || ce.clean[at] != 2)
				continue;
			float& d = cache[at * 2];
			float& rearAt = cache[at * 2 + 1];
			if (std::isnan(d)) {
				double g[3] = {0, 0, 0};
				const double img[2] = {cv.u0 + (i + 0.5) * cv.cell, cv.v0 + (j + 0.5) * cv.cell};
				for (int b = 0; b < 2; ++b)
					g[m[b]] = ToModel(cf, b, img[b]);
				// The reach of the part this cell is in, in C, along each
				// hull view's shared axis (CastHull).
				double want[kViewSlots][2];
				for (int t = 0; t < hs.nh; ++t) {
					const HullSet::Hull& h = hs.hulls[t];
					const int ms = h.fr.m[SharedAxis(hs, h)];
					const int bs = m[0] == ms ? 0 : 1;
					int lo, hi;
					RunReach(ce.clean.data(), cv.gw, cv.gh, i, j, 1 - bs, lo, hi);
					CellsToModel(cf, bs, lo, hi, want[t][0], want[t][1]);
				}
				double b = 0;
				const bool hit = CastHull(hs, g, b, want);
				d = hit ? static_cast<float>(g[hs.md]) : -1e30f;
				rearAt = hit ? static_cast<float>(b) : -1e30f;
			}
			if (d < -1e29f)
				continue;
			const double w = (1 - d2) * (1 - d2);
			sum += w * d;
			sumBack += w * rearAt;
			weights += w;
			++samples;
		}
	if (weights <= 0)
		return false;
	depth = sum / weights;
	back = sumBack / weights;
	return true;
}

// ZBrush's canvas depth (defined with the scan for it, DepthScan).
static bool DepthFound(double& empty);
static bool DepthAtDoc(double x, double y, double& v);
static bool DepthSame(double a, double b);
static bool CanvasDepth(double x, double y, double reach, double kp, double& z, double& width, int& samples);
// The camera as the depth planes need it: its axes (as ViewAxes gives them),
// the pivot's document point, the zoom, and the document's middle, which
// perspective is taken about.
// A point's depth Z towards the camera is (pivot - value) / zoom model units
// (DepthZ), pivot the model's pivot depth ZBrush holds (PivotDepth); across,
// a document point is the pivot's offset / zoom scaled by 1 - Z * invD
// (perspective: one over the eye's distance from the pivot; 0, flat, as
// ZBrush draws with Persp off).
// Checked against both silhouettes (the visual hull's front along each row
// of a frame): turned 13-16 degrees off Front at zoom 2.65 to 6.21, off by
// 5-7 with the pivot and 280-366 without (build 196 left it out, and the side
// cell showed the cheek and ear for the nose); snapped to Front, where ZBrush
// puts the pivot to 0, off by 3. And frames up to 70 degrees apart agree:
// 0-2% of points impossible. Builds 177-197 fitted a depth scale, offset and
// perspective to the frames and silhouettes instead (to make up for a pivot
// held through snaps), and what they fitted (x1.114 -38, eye at 1800) put
// 40-63% of points impossible: the front cell on the hair, from the side.
// invD: perspective (ProjInvD), 0 flat.
struct Cam {
	double d[3][3];
	double px, py, r, pivot, cx, cy;
	double invD = 0;
};

// ZBrush's projection (Draw > Persp), from its own record in ZBrush.exe's
// data (x64dbg, ZBrush 2023, build 207): floats docW/2 and docH/2 (the
// perspective's centre), 0, the eye's distance in document pixels, an int of
// switches (bit 0 Persp; 0x559 with it on, 0x558 off, in Horizontal: bit 6 is
// not Vertical), the field of view in degrees and the crop factor. The
// distance holds the field of view, focal length and crop: half the
// document's width / tan(half the angle) * crop, 1415.28 for 50 mm on 1019 x
// 776 up to zoom 1.38, then 1026.9 x the zoom (0.7256 of it: 1.568 to 3.088,
// build 213's log); it moves during drags (to 1524) and settles back. Two
// copies; only one followed the Draw palette, so the one that changed last
// is read. ZBrush draws about the document's middle with the eye at that
// distance (E, document pixels): a point Z = zoom * depth in front of the
// pivot's plane at E / (E - Z) times its flat place, and its depth value
// pivot - 2E - Z * E / (E - Z) (DepthZ: ZBrush's depth dumped at zooms 0.91,
// 1 and 2.33, within 0.08-0.18 of 650). Builds 207-213 took the eye as 1415.28
// x the square root of the zoom, fitted to those dumps' outlines, which near
// zoom 1 tell the two apart by under a pixel; at 2.33 their depth fit it 8
// off, so 208-213 fitted the depth's constant to the points per frame. The
// zoom is the overlay's ratio (ZBrush's scale over the anchor's, 40.83 in
// that project).
static bool ReadOwn(uintptr_t at, void* out, size_t n);
static double gTestProjD0 = 0;  // tests: Persp with this eye distance (0 flat)

// Persp on and the eye's distance (document pixels), from ZBrush's
// projection record (ZbNative.h). False if it cannot be read.
static bool ProjRead(double, double, bool& persp, double& d0)
{
	if (!zbn::Projection(persp, d0))
		return false;
	// Logged at each switch of Persp, and for the eye once it has held a
	// second: it moves through drags and settles back (build 211: 1415 to 1524
	// and back, 30 lines a second).
	static int lastPersp = -1;
	static double lastD0 = 0, heldD0 = 0;
	static DWORD heldSince = 0;
	if (d0 != heldD0) {
		heldD0 = d0;
		heldSince = GetTickCount();
	}
	// Persp switched (by hand or by Auto Persp): what the mode showing wants
	// from now on (RSIsOn "perspwanted").
	if (lastPersp >= 0 && persp != (lastPersp == 1))
		gPerspFor[gMode == 1] = persp;
	if (persp != (lastPersp == 1) || lastPersp < 0 || (fabs(d0 - lastD0) > 0.01 && GetTickCount() - heldSince >= 1000)) {
		lastPersp = persp;
		lastD0 = d0;
		if (FILE* fl = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
			fprintf(fl, "%lu projection: Persp %s, eye at %.2f\n", GetTickCount(), persp ? "on" : "off", d0);
			fclose(fl);
		}
	}
	return true;
}


// The camera's perspective at zoom r: one over the eye's distance from the
// pivot's plane in model units (Cam::invD), 0 with Persp off: the zoom over
// ZBrush's eye in document pixels. The tests give the eye below zoom 1.38 and
// follow ZBrush's record above it.
static double ProjInvD(double docW, double docH, double r)
{
	if (r <= 0)
		return 0;
	if (gTesting)
		return gTestProjD0 > 0 ? r / std::max(gTestProjD0, 0.72562 * r * gTestProjD0) : 0;
	bool persp;
	double eye;
	return ProjRead(docW, docH, persp, eye) && persp && eye > 0 ? r / eye : 0;
}

// A depth plane's value as depth towards the camera, model units. pivot: the
// value at depth 0. With Persp on, ZBrush's value is that less zoom * z / (1
// - z * invD), and that is ZBrush's pivot less twice the eye's distance
// (TakeFrame).
static double DepthZ(const Cam& c, double value)
{
	const double w = (c.pivot - value) / c.r;
	return c.invD > 0 ? w / (1 + w * c.invD) : w;
}

static void CamUnproject(const Cam& c, double x, double y, double z, double invD, double g[3])
{
	const double s = 1 - z * invD;
	const double ax = ((x - c.cx) * s - (c.px - c.cx)) / c.r, ay = ((y - c.cy) * s - (c.py - c.cy)) / c.r;
	for (int t = 0; t < 3; ++t)
		g[t] = ax * c.d[0][t] + ay * c.d[1][t] + z * c.d[2][t];
}

static bool CamProject(const Cam& c, const float g[3], double invD, double& x, double& y, double& z)
{
	double s[3];
	for (int a = 0; a < 3; ++a)
		s[a] = g[0] * c.d[a][0] + g[1] * c.d[a][1] + g[2] * c.d[a][2];
	z = s[2];
	const double q = 1 - z * invD;
	if (q <= 0.05)
		return false;
	x = c.cx + (s[0] * c.r + (c.px - c.cx)) / q;
	y = c.cy + (s[1] * c.r + (c.py - c.cy)) / q;
	return true;
}

static bool CloudDepth(const Cam& c, double qx, double qy, double reach, double& front, double& thick, int& samples);
static bool CloudHas();
static bool SymmetryMid(const double g[3], double& mid);
static bool LiveCam(const OverlayState& st, const double d[3][3], Cam& c);
static void CamPoint(const Cam& c, double x, double y, double z, double g[3]);
static bool CameraAxes(double d[3][3]);
static void RotDump(FILE* f);
// Canvas readings since the last multiview log line: used, not covering the
// screen's model, still being drawn.
static int gCanvasUsed = 0, gCanvasUncovered = 0, gCanvasDrawing = 0;

// Multiview: a view other than the one being looked at (C, the showing
// view) shows the same part of the model. Both views' anchors (ViewFrame)
// place their images on the model, so an axis the two views share (height,
// between Front and Left) maps across: the same model point, zoomed alike.
// Along the
// axis that is depth for C (across, in Left seen from Front), the part being
// looked at is centred: the model's extent there within the band shown, so
// zoomed into the face, the side view shows the head. Zoomed in closer than
// the head's depth, it goes to the surface C shows (SurfaceDepth: the nose, not
// the middle of the skull). Without both silhouettes the view is placed by
// the camera as Classic would show it.
static bool MultiviewLayout(int slot, const OverlayState& st, OverlayState& out, std::string& path)
{
	if (!ViewLayout(slot, st, out, path))
		return false;
	// The camera: at view c when snapped to one (its image, if it has one,
	// only for the silhouettes); its axes from ZBrush's rotation at any angle
	// (turned freely, in perspective, in a view without an image: builds
	// 137-174 tracked only snapped to a view with an image), a snapped view's
	// when the rotation copies are not found.
	const int c = gActiveView >= 0 && gActiveView < kDefaultView && !gViewAway ? gActiveView : -1;
	// The view snapped to shows its image as Classic does, on the pivot's
	// plane; in perspective the part looked at is nearer or farther and drawn
	// larger or smaller, so that view is laid out like the others then.
	const bool persp = ProjInvD(st.docW, st.docH, st.ratio) > 0;
	if ((c == slot && !persp) || st.ratio <= 0)
		return true;
	const bool haveC = c >= 0 && gViews[c].used;
	double dc[3][3];
	if (!CameraAxes(dc)) {
		if (c < 0)
			return true;
		ViewAxes(c, dc);
	}
	// Whether the camera has turned since this slot's last layout: neither
	// easing below applies then (see the depth's).
	bool turning = false;
	if (slot >= 0 && slot < kViewSlots) {
		static double lastDc[kViewSlots][3][3] = {};
		for (int i = 0; i < 3; ++i)
			for (int k = 0; k < 3; ++k)
				turning = turning || fabs(dc[i][k] - lastDc[slot][i][k]) > 1e-4;
		memcpy(lastDc[slot], dc, sizeof lastDc[slot]);
	}
	const MaskExtent& ve = ExtentFor(slot);
	const View& vv = gViews[slot];
	const ViewFrame vf = FrameFor(slot, 0, 0);
	// C's window in its image space: centre and half size per screen axis.
	// The window is the part of the viewport beside the panel, where the
	// model is worked on and which the cell shows (DrawPanelCell). Builds
	// 137-151 took the whole viewport, whose middle is under the panel: the
	// surface was looked for right of what was being looked at, and the
	// part found sat a quarter of the cell right of its middle (the hand off
	// the cell's edge).
	int vx0, vy0, vx1, vy1;
	const double kp = st.pixelsPerDoc > 0 ? st.pixelsPerDoc : 1;
	{
		const int w = static_cast<int>(st.docW * kp + 0.5), h = static_cast<int>(st.docH * kp + 0.5);
		ViewportRect(w, h, vx0, vy0, vx1, vy1);
		int px, py, pw, ph;
		PanelRect(w, h, px, py, pw, ph);
		if (gPanelLeft)
			vx0 = px + pw;
		else
			vx1 = px;
	}
	const double midX = (vx0 + vx1) * 0.5 / kp, midY = (vy0 + vy1) * 0.5 / kp;
	// The window's middle and half size in model units: from the pivot along
	// the camera's right and down, at zoom 1 (a view's image point is G = s *
	// (img - anchor) * f, and C's image placed by the camera reduces to this,
	// its anchor and scale cancelling: no image of C is needed).
	const double gx = (midX - st.px) / st.ratio, gy = (midY - st.py) / st.ratio;
	const double halfM[2] = {(vx1 - vx0) * 0.5 / kp / st.ratio, (vy1 - vy0) * 0.5 / kp / st.ratio};
	double centreV[2] = {0, 0}, halfV[2] = {0, 0};
	int depthAxis = -1;
	// The middle of the window in model units, and its depth: the surface the
	// camera shows there, along its axis towards the camera.
	double g[3];
	for (int t = 0; t < 3; ++t)
		g[t] = gx * dc[0][t] + gy * dc[1][t];
	Cam cam;
	const bool camOk = LiveCam(st, dc, cam);
	int samples = 0;
	bool focus = false, held = false, fromCanvas = false;
	double front = 0, thick = 0;  // the surface towards the camera, the part's thickness behind it
	{
		// From the points of ZBrush's finished frames (CloudDepth), never the
		// plane as it is: ZBrush draws it part by part nearly all the time
		// the view moves, and builds 164-171 read it mid-draw (the body behind
		// the face, a few pixels, an empty plane) however they checked it.
		// Within a quarter of the window's smaller side. With too little in
		// reach (a part no finished frame has shown yet, or the middle off the
		// model) the last reading stays: the silhouettes put the far side
		// elsewhere (build 172: -120 for the map's 268, the cell 60 px off
		// and back within 5 layouts), and are used only before any frame.
		static double heldFront = 0, heldThick = 0;
		static bool haveHeld = false;
		const double reach = 0.25 * std::min(vx1 - vx0, vy1 - vy0) / kp / st.ratio;
		// A surface on V's silhouette, or within 15% of its size of it: the
		// points read with a wrong pivot depth or depth scale sit off the model.
		auto onModel = [&](double depth) {
			if (!ve.ok)
				return true;
			double p[3];
			CamPoint(cam, midX, midY, depth, p);
			for (int a = 0; a < 2; ++a) {
				double g0, g1;
				CellsToModel(vf, a, a == 0 ? ve.i0 : ve.j0, a == 0 ? ve.i1 : ve.j1, g0, g1);
				const double margin = 0.15 * (g1 - g0);
				if (p[vf.m[a]] < g0 - margin || p[vf.m[a]] > g1 + margin)
					return false;
			}
			return true;
		};
		// The points first; snapped to a view with a silhouette, the
		// silhouettes when the points have nothing there. Builds 195-198 took
		// the silhouettes first when snapped, but two silhouettes only bound the
		// model (the visual hull): from the side the mouth's, chin's and
		// forehead's surface came out at the cheek's depth, 150-180 units off,
		// and the front cell off its window (dll\test). (Build 194's black side
		// cell, which they were for, was the points' pivot depth held from
		// before a snap, PivotDepth.)
		if (gAuto3D && camOk && CloudDepth(cam, midX, midY, reach, front, thick, samples) && onModel(front))
			focus = fromCanvas = true;
		if (!focus && gAuto3D && haveC) {
			OverlayState cs;
			std::string cpath;
			if (ViewLayout(c, st, cs, cpath) && cs.ratio > 0) {
				const ViewFrame cf = FrameFor(c, cs.offX, cs.offY);
				const double centreC[2] = {(midX - cs.px) / cs.ratio + cs.ax + cs.offX, (midY - cs.py) / cs.ratio + cs.ay + cs.offY};
				const double halfC[2] = {(vx1 - vx0) * 0.5 / kp / cs.ratio, (vy1 - vy0) * 0.5 / kp / cs.ratio};
				double cd[3][3], depth = 0, back = 0;
				ViewAxes(c, cd);
				int md;
				double sd;
				ScreenAxis(cd, 2, md, sd);
				if (SurfaceDepth(c, cf, centreC, 0.5 * std::min(halfC[0], halfC[1]), depth, back, samples)) {
					front = sd * depth;
					thick = front - sd * back;
					focus = true;
				}
			}
		}
		if (!focus && gAuto3D && haveHeld) {
			front = heldFront;
			thick = heldThick;
			focus = held = true;
		}
		if (focus && !held) {
			heldFront = front;
			heldThick = thick;
			haveHeld = true;
		}
		// A jump in the depth (the middle moving onto a part nearer or
		// farther: build 173, 140 to 297 in a frame, the cell 190 px) is eased
		// over about 150 ms, 50 ms a step of 1/e, so the cell glides there;
		// smaller changes, as the middle moves over one part, are followed as
		// they are. The layout is asked for again until it has arrived.
		// Not while the camera turns: the depth is along the camera's axis, so
		// the eased depth from before put on the turned ray is off the surface
		// (builds up to 216: a turn put the point 430 units behind the face,
		// the cell far off until 150 ms after letting go).
		if (focus) {
			static double easedFront = 0, easedThick = 0;
			static LARGE_INTEGER easedAt = {};
			static bool started = false, easing = false;
			LARGE_INTEGER t, qf;
			QueryPerformanceCounter(&t);
			QueryPerformanceFrequency(&qf);
			if (started && !gTesting && !turning && (easing || fabs(front - easedFront) > 15 || fabs(thick - easedThick) > 15)) {
				// At most a frame's time a step (the layout is not asked for
				// while the camera is still: the first step after a pause
				// would otherwise be the whole jump).
				const double ms = std::min(33.0, 1000.0 * (t.QuadPart - easedAt.QuadPart) / qf.QuadPart);
				const double a = 1 - exp(-ms / 50.0);
				easedFront += (front - easedFront) * a;
				easedThick += (thick - easedThick) * a;
				easing = fabs(front - easedFront) > 0.5 || fabs(thick - easedThick) > 0.5;
			} else {
				easing = false;
			}
			if (!easing) {
				easedFront = front;
				easedThick = thick;
			}
			started = true;
			easedAt = t;
			front = easedFront;
			thick = easedThick;
			if (easing) {
				EnterCriticalSection(&gOverlayLock);
				gRedrawPending = true;
				LeaveCriticalSection(&gOverlayLock);
			}
			// The point on the ray through the window's middle at that depth
			// (in perspective the ray is not along the camera's axis).
			CamPoint(cam, midX, midY, front, g);
			// Symmetry: left to right, the middle of the model along its X
			// axis through that point (a cheek looked at from the side puts
			// the front cell on the face's middle, not on the cheek).
			double mid;
			if (gSymmetry && SymmetryMid(g, mid))
				g[0] = mid;
		}
	}
	{
		// Each silhouette once a session in the log, as text (# model, .
		// background, blank not seen; at most 100 columns), with its bounds
		// and axes: build 122 found every surface 3% in from the near edge,
		// at every height.
		static bool dumped[kViewSlots] = {};
		for (int w = 0; w < kDefaultView; ++w) {
			const View& v = gViews[w];
			if (dumped[w] || !v.used || v.mask.size() != static_cast<size_t>(v.gw) * v.gh || v.gw <= 0)
				continue;
			dumped[w] = true;
			const MaskExtent& e = ExtentFor(w);
			double d[3][3];
			ViewAxes(w, d);
			if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
				fprintf(f, "%lu silhouette of view %d (straight structures removed: %d cells): %d x %d cells of %.2f from %.1f %.1f, model cells %d..%d by %d..%d, right %+.0f %+.0f %+.0f down %+.0f %+.0f %+.0f towards %+.0f %+.0f %+.0f\n",
					GetTickCount(), w, e.removed, v.gw, v.gh, v.cell, v.u0, v.v0, e.i0, e.i1, e.j0, e.j1,
					d[0][0], d[0][1], d[0][2], d[1][0], d[1][1], d[1][2], d[2][0], d[2][1], d[2][2]);
				const int step = (v.gw + 99) / 100;
				for (int j = 0; j < v.gh; j += step) {
					std::string line;
					for (int i = 0; i < v.gw; i += step) {
						unsigned char best = 0;
						for (int dj = 0; dj < step && j + dj < v.gh; ++dj)
							for (int di = 0; di < step && i + di < v.gw; ++di)
								best = std::max(best, e.clean[static_cast<size_t>(j + dj) * v.gw + i + di]);
						line += best == 2 ? '#' : best == 1 ? '.' : ' ';
					}
					fprintf(f, "  |%s|\n", line.c_str());
				}
				fclose(f);
			}
		}
	}
	// The cell shows a window the size of the camera's (DrawPanelCell fits the
	// same screen area), so its half size per screen axis is the camera's, in
	// V's units. Its middle: the surface the camera shows at the window's
	// middle, so the cell shows in its middle what the viewport does. Builds
	// 150-198 moved it into the part by half its thickness (at most a quarter
	// of the window), for a creature's hand; on a head the front cell then
	// sat on the middle of the head for the side of the nose or an eye, and
	// the test suite (dll\test) found every cell a quarter to a third of the
	// window off the point looked at, at every angle and zoom.
	// In perspective the surface looked at is drawn larger by 1 / (1 - depth *
	// invD) than on the pivot's plane (CamProject): the cell shows its image
	// that much larger, and so a window that much smaller, to match it.
	double grow = 1;
	if (focus && cam.invD > 0)
		grow = 1 / std::max(0.05, 1 - front * cam.invD);
	double along = 0;
	int da = 0;
	for (int a = 0; a < 2; ++a) {
		halfV[a] = halfM[a] / vf.f / grow;
		if (fabs(dc[2][vf.m[a]]) > along) {
			along = fabs(dc[2][vf.m[a]]);
			da = a;
		}
	}
	for (int a = 0; a < 2; ++a)
		centreV[a] = ToImage(vf, a, g[vf.m[a]]);
	// The camera snapped, V seeing straight across its depth, and no surface
	// found: the band of V's silhouette the window spans along the axis they
	// share.
	if (along > 0.999 && !focus) {
		depthAxis = da;
		centreV[da] = vf.anchor[da];
	}
	if (depthAxis >= 0 && ve.ok) {
		// The band shown along the shared axis, and the model's extent
		// across it within the band.
		const int o = 1 - depthAxis;
		const double origin = o == 0 ? vv.u0 : vv.v0;
		const int n = o == 0 ? vv.gw : vv.gh;
		const int from = std::max(0, static_cast<int>(floor((centreV[o] - halfV[o] - origin) / vv.cell)));
		const int to = std::min(n - 1, static_cast<int>(floor((centreV[o] + halfV[o] - origin) / vv.cell)));
		const std::vector<int>& mins = o == 0 ? ve.colMin : ve.rowMin;
		const std::vector<int>& maxs = o == 0 ? ve.colMax : ve.rowMax;
		int lo = -1, hi = -1;
		for (int i = from; i <= to; ++i)
			if (mins[i] >= 0) {
				lo = lo < 0 ? mins[i] : std::min(lo, mins[i]);
				hi = std::max(hi, maxs[i]);
			}
		const double across = depthAxis == 0 ? vv.u0 : vv.v0;
		if (lo >= 0)
			centreV[depthAxis] = across + (lo + hi + 1) * 0.5 * vv.cell;
	}
	{
		// Logged when what it went by changes: the views, whether the surface
		// was found, and where (model units; moves of a 25th of the window), at
		// most every 100 ms for moves. Builds 147-183 also read ZBrush's depth
		// plane over the window for the line, 25,000 reads of a few bytes:
		// 25-40 ms a layout, nearly every frame while the model moved (the
		// overlay at 21 fps, its reference stage 44 ms of a 51 ms frame).
		static int lastC = -1, lastSlot = -1, lastFocus = -1;
		static double lastG[3] = {0, 0, 0};
		static DWORD loggedAt = 0;
		const double tol = std::max(halfM[0], halfM[1]) * 2 / 25;
		const int how = held ? 2 : focus ? 1 : 0;
		const bool moved = fabs(g[0] - lastG[0]) > tol || fabs(g[1] - lastG[1]) > tol || fabs(g[2] - lastG[2]) > tol;
		if (c != lastC || slot != lastSlot || how != lastFocus || (moved && GetTickCount() - loggedAt >= 100)) {
			lastC = c;
			lastSlot = slot;
			lastFocus = how;
			loggedAt = GetTickCount();
			memcpy(lastG, g, sizeof lastG);
			if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
				fprintf(f, "%lu multiview %d from %d: %s (%d cells), model point %.0f %.0f %.0f (front %.0f, thick %.0f), towards the camera %+.2f %+.2f %+.2f, V centre %.0f %.0f half %.0f %.0f, depth axis %d\n",
					GetTickCount(), slot, c, held ? "surface held (none in reach)" : fromCanvas ? "surface from the canvas depth" : focus ? "surface from the silhouettes" : "band only",
					samples, g[0], g[1], g[2], front, thick, dc[2][0], dc[2][1], dc[2][2],
					centreV[0], centreV[1], halfV[0], halfV[1], depthAxis);
				fclose(f);
			}
		}
	}
	// Document pixels per V image pixel: the camera's per model unit, by V's
	// model units per image pixel.
	out.ratio = st.ratio * vf.f * grow;
	out.offX = out.offY = 0;
	// ZBrush's camera can jump in a frame (a zoom step: build 175, 595 to 382,
	// the cell 217 px; the model framed): a jump of the cell's middle by over
	// half its window, or of its zoom by over 15%, is eased over about 150 ms
	// like the depth's; moves smaller than that, as the view is panned, are
	// followed as they are. Not while the camera turns: the cell then
	// follows the turn as it is, not behind it.
	if (slot >= 0 && slot < kViewSlots) {
		struct Eased { double x, y, logR; LARGE_INTEGER at; bool started, easing; };
		static Eased eased[kViewSlots] = {};
		Eased& e = eased[slot];
		LARGE_INTEGER t, qf;
		QueryPerformanceCounter(&t);
		QueryPerformanceFrequency(&qf);
		const double logR = log(out.ratio);
		const bool jump = fabs(centreV[0] - e.x) > halfV[0] * 0.5 || fabs(centreV[1] - e.y) > halfV[1] * 0.5 || fabs(logR - e.logR) > log(1.15);
		if (e.started && !gTesting && !turning && (e.easing || jump)) {
			const double ms = std::min(33.0, 1000.0 * (t.QuadPart - e.at.QuadPart) / qf.QuadPart);
			const double a = 1 - exp(-ms / 50.0);
			e.x += (centreV[0] - e.x) * a;
			e.y += (centreV[1] - e.y) * a;
			e.logR += (logR - e.logR) * a;
			e.easing = fabs(centreV[0] - e.x) > halfV[0] * 0.01 || fabs(centreV[1] - e.y) > halfV[1] * 0.01 || fabs(logR - e.logR) > 0.002;
		} else {
			e.easing = false;
		}
		if (!e.easing) {
			e.x = centreV[0];
			e.y = centreV[1];
			e.logR = logR;
		}
		e.started = true;
		e.at = t;
		centreV[0] = e.x;
		centreV[1] = e.y;
		out.ratio = exp(e.logR);
		if (e.easing) {
			EnterCriticalSection(&gOverlayLock);
			gRedrawPending = true;
			LeaveCriticalSection(&gOverlayLock);
		}
	}
	out.px = midX - out.ratio * (centreV[0] - out.ax);
	out.py = midY - out.ratio * (centreV[1] - out.ay);
	return true;
}

static std::wstring DisplayPath()
{
	return ProjectFolder() + L"display.txt";
}

static void SaveDisplay()
{
	if (FILE* f = _wfopen(DisplayPath().c_str(), L"wb")) {
		fprintf(f, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", gMode, gPanelLeft, gMulti, gMultiA, gMultiB, gBackGrey,
			gCells[0], gCells[1], gCells[2], gCells[3], gAuto3D, gGamma, gSat, gModelOpacity, gAutoPersp, gCellZoomOut, gSymmetry);
		fclose(f);
	}
}

static bool gDisplayLoaded = false;

static void LoadDisplay()
{
	if (gDisplayLoaded)
		return;
	gDisplayLoaded = true;
	if (FILE* f = _wfopen(DisplayPath().c_str(), L"rb")) {
		int v[17] = {0, 0, 1, 0, 3, 48, 0, 3, 4, 1, 1, 100, 100, 75, 0, 200, 1};
		const int n = fscanf(f, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9],
			&v[10], &v[11], &v[12], &v[13], &v[14], &v[15], &v[16]);
		gAuto3D = n < 11 || v[10] != 0;
		gSymmetry = n < 17 || v[16] != 0;  // build 263
		gAutoPersp = n >= 15 && v[14] != 0;  // build 207
		gCellZoomOut = n >= 16 ? std::max(100, std::min(v[15], 1000)) : 200;  // build 222
		// Gamma, Saturation and Model Opacity (build 142; older files keep the defaults).
		if (n >= 14) {
			gGamma = std::max(20, std::min(v[11], 300));
			gSat = std::max(0, std::min(v[12], 200));
			gModelOpacity = std::max(0, std::min(v[13], 100));
		}
		if (n >= 10)
			for (int i = 0; i < 4; ++i)
				gCells[i] = v[6 + i] >= -1 && v[6 + i] < 6 ? v[6 + i] : -1;
		if (n >= 6) {
			gMode = v[0] == 1;
			gPanelLeft = v[1] != 0;
			gMulti = v[2] != 0;
			gMultiA = v[3] >= 0 && v[3] < 6 ? v[3] : 0;
			gMultiB = v[4] >= 0 && v[4] < 6 ? v[4] : 3;
			gBackGrey = v[5] >= 0 && v[5] < 256 ? v[5] : 48;
		}
		fclose(f);
	}
}

// The silhouette as currently on the canvas, in image space (doc x =
// px + ratio * (u - ax - offX), as BuildRefLayer places the image), sampled
// on the grid of g (whose size is set here if empty).
// ZBrush's canvas depth at document points, read a row at a time: 1 the
// model, 0 the empty canvas, -1 unknown (no buffer found, off it, unread).
struct DepthRows {
	int row = -1;
	bool ok = false;
	std::vector<unsigned char> data;
	int At(double x, double y);
};
static bool DepthFound(double& empty);

static void SampleSilhouette(const OverlayState& st, double offX, double offY, View& g, std::vector<unsigned char>& out, bool depthOnly = false)
{
	if (g.gw == 0) {
		g.cell = st.docW / 640.0;
		g.gw = 1280;
		g.gh = static_cast<int>(st.docH * 2 / g.cell + 0.5);
		g.u0 = -st.docW * 0.5;
		g.v0 = -st.docH * 0.5;
	}
	out.assign(static_cast<size_t>(g.gw) * g.gh, 0);
	const double k = st.pixelsPerDoc;
	// Only the viewport: ZBrush's interface over the document's edges is not
	// the model.
	int vx0, vy0, vx1, vy1;
	ViewportRect(gKeyW, gKeyH, vx0, vy0, vx1, vy1);
	// Nor is anything drawn over the canvas (the view gizmo, menus, popups:
	// 128 in gKeyShare), which stays unknown; and a cell is only the model
	// where ZBrush's depth has the model too, and only the canvas where it is
	// empty (build 202: a floating palette and a slider's tooltip were saved
	// into the Front outline as model, and matching it then slid the image 14
	// and 33 document pixels off the model).
	DepthRows depth;
	for (int j = 0; j < g.gh; ++j) {
		const double v = g.v0 + (j + 0.5) * g.cell;
		const int yp = static_cast<int>(floor((st.py + st.ratio * (v - st.ay - offY)) * k));
		if (yp < vy0 || yp >= vy1)
			continue;
		for (int i = 0; i < g.gw; ++i) {
			const double u = g.u0 + (i + 0.5) * g.cell;
			const int xp = static_cast<int>(floor((st.px + st.ratio * (u - st.ax - offX)) * k));
			if (xp < vx0 || xp >= vx1)
				continue;
			const unsigned char key = gKeyShare[static_cast<size_t>(yp) * gKeyW + xp];
			if (key == 128 && !depthOnly)
				continue;
			const unsigned char seen = key < 128 ? 2 : 1;
			const int d = k > 0 ? depth.At((xp + 0.5) / k, (yp + 0.5) / k) : -1;
			out[static_cast<size_t>(j) * g.gw + i] = depthOnly ? (d < 0 ? 0 : d ? 2 : 1) :
				d < 0 || d == (seen == 2) ? seen : 0;
		}
	}
}

// Complete off-screen cells from the same view's saved outline, after its
// visible part agrees with fresh depth. Do not replace current visible data
// or borrow an unrelated/stale outline merely to pass the coverage check.
static size_t CompleteFitSilhouette(const View& grid, const View& saved, std::vector<unsigned char>& current)
{
	if (saved.cell<=0 || saved.gw<=0 || saved.gh<=0 || saved.mask.size()!=size_t(saved.gw)*saved.gh ||
		current.size()!=size_t(grid.gw)*grid.gh) return 0;
	auto at = [&](int x,int y) -> unsigned char {
		const double u=grid.u0+(x+0.5)*grid.cell, v=grid.v0+(y+0.5)*grid.cell;
		const int i=int(floor((u-saved.u0)/saved.cell)),j=int(floor((v-saved.v0)/saved.cell));
		return i>=0 && j>=0 && i<saved.gw && j<saved.gh ? saved.mask[size_t(j)*saved.gw+i] : 0;
	};
	int both=0,either=0;
	for(int y=0;y<grid.gh;++y) for(int x=0;x<grid.gw;++x) {
		const auto a=current[size_t(y)*grid.gw+x],b=at(x,y);
		if(!a || !b) continue;
		both+=a==2 && b==2; either+=a==2 || b==2;
	}
	if(either<40 || both<either*0.8) return 0;
	size_t filled=0;
	for(int y=0;y<grid.gh;++y) for(int x=0;x<grid.gw;++x) {
		auto& value=current[size_t(y)*grid.gw+x];
		if(!value) { value=at(x,y); filled+=value!=0; }
	}
	return filled;
}

// How well cur, shifted by (ox, oy) cells, matches saved: model cells in
// both over model cells in either, where both were seen. -1 if too little.
static double MaskScore(const View& g, const std::vector<unsigned char>& cur, int ox, int oy, int step)
{
	int both = 0, either = 0;
	for (int j = 0; j < g.gh; j += step) {
		const int cj = j - oy;
		if (cj < 0 || cj >= g.gh)
			continue;
		const unsigned char* a = &g.mask[static_cast<size_t>(j) * g.gw];
		const unsigned char* b = &cur[static_cast<size_t>(cj) * g.gw];
		for (int i = 0; i < g.gw; i += step) {
			const int ci = i - ox;
			if (ci < 0 || ci >= g.gw)
				continue;
			const int x = a[i], y = b[ci];
			if (!x || !y)
				continue;
			both += x == 2 && y == 2;
			either += x == 2 || y == 2;
		}
	}
	const int minEither = 40 / (step * step) + 4;
	return either >= minEither ? static_cast<double>(both) / either : -1;
}

// The share of saved's model cells that cur sees (on the canvas, model or
// not) with cur shifted by (ox, oy) cells: how much of the model a match
// could be judged on.
static double MaskCoverage(const View& g, const std::vector<unsigned char>& cur, int ox, int oy)
{
	int model = 0, seen = 0;
	for (int j = 0; j < g.gh; ++j) {
		const int cj = j - oy;
		const unsigned char* a = &g.mask[static_cast<size_t>(j) * g.gw];
		for (int i = 0; i < g.gw; ++i) {
			if (a[i] != 2)
				continue;
			++model;
			const int ci = i - ox;
			seen += cj >= 0 && cj < g.gh && ci >= 0 && ci < g.gw && cur[static_cast<size_t>(cj) * g.gw + ci] != 0;
		}
	}
	return model ? static_cast<double>(seen) / model : 0;
}

static void RunViewJob(const OverlayState& st)
{
	const int slot = gViewJobSlot, job = gViewJob;
	if (slot < 0 || slot >= kViewSlots || gKeyShare.empty())
		return;
	View& v = gViews[slot];
	if (job == 1) {
		v.gw = 0;
		SampleSilhouette(st, st.offX, st.offY, v, v.mask);
		size_t model = 0;
		for (unsigned char m : v.mask)
			model += m == 2;
		if (model < 50)
			v.mask.clear();
		SaveMask(slot);
		gViewScore = static_cast<double>(model);
		gViewShiftX = gViewShiftY = 0;
		EnterCriticalSection(&gOverlayLock);
		ViewLog(v.mask.empty() ? "record failed (model not seen)" : "recorded", slot);
		LeaveCriticalSection(&gOverlayLock);
		return;
	}
	if (v.mask.empty())
		return;
	std::vector<unsigned char> cur;
	SampleSilhouette(st, 0, 0, v, cur);
	// Coarse to fine: every 8th cell over half the document each way, then
	// narrower and denser around the best.
	int bx = 0, by = 0;
	double best = -1;
	const int rx = v.gw / 4, ry = v.gh / 4;
	for (int oy = -ry; oy <= ry; oy += 8)
		for (int ox = -rx; ox <= rx; ox += 8) {
			const double s = MaskScore(v, cur, ox, oy, 8);
			if (s > best) { best = s; bx = ox; by = oy; }
		}
	static const int kPasses[3][2] = {{8, 4}, {3, 2}, {1, 1}};  // reach, sampling
	for (int pass = 0; pass < 3 && best >= 0; ++pass) {
		const int r = kPasses[pass][0], step = kPasses[pass][1];
		int nx = bx, ny = by;
		double nb = -1;
		for (int oy = by - r; oy <= by + r; ++oy)
			for (int ox = bx - r; ox <= bx + r; ++ox) {
				const double s = MaskScore(v, cur, ox, oy, step);
				if (s > nb) { nb = s; nx = ox; ny = oy; }
			}
		bx = nx;
		by = ny;
		best = nb;
	}
	double fx = bx, fy = by;
	if (best > 0) {
		// Sub-cell: a parabola through the scores either side.
		const double l = MaskScore(v, cur, bx - 1, by, 1), r = MaskScore(v, cur, bx + 1, by, 1);
		const double u = MaskScore(v, cur, bx, by - 1, 1), d = MaskScore(v, cur, bx, by + 1, 1);
		if (l >= 0 && r >= 0 && l + r - 2 * best < 0)
			fx += 0.5 * (l - r) / (l + r - 2 * best);
		if (u >= 0 && d >= 0 && u + d - 2 * best < 0)
			fy += 0.5 * (u - d) / (u + d - 2 * best);
	}
	gViewScore = best;
	gViewShiftX = fx * v.cell;
	gViewShiftY = fy * v.cell;
	// Zoomed in on a part, the canvas sees a little of the model, and sliding
	// the saved outline until all-model cells cover that window scores near
	// 1 anywhere (build 146: zoomed in on the hand, "matched ... score 0.969
	// shift -405.13 271.44", and the PureRef panel jumped off the model). A
	// match is judged only with most of the saved model in view.
	const double coverage = best >= 0 ? MaskCoverage(v, cur, bx, by) : 0;
	EnterCriticalSection(&gOverlayLock);
	if (gCamOk) {
		// ZBrush's camera is read from its memory, and it puts the model where
		// ZBrush draws it (the depth frames of a session fit it to under a
		// unit at zooms 0.87 to 4.07, also after turning and snapping back).
		// A saved outline only adds its own errors: build 204 matched the
		// Front view 0.6 s after the overlay started, "shift 6.45 -22.05",
		// and moved a calibrated image off the model. Logged, not applied.
		ViewLog("match not used, the camera is read from memory", slot);
	} else if (abs(bx) >= rx - 2 || abs(by) >= ry - 2) {
		// At the end of the search: no real match.
		ViewLog("match at the edge of the search, not moved", slot);
	} else if (best >= 0.6 && coverage < 0.6) {
		char what[96];
		snprintf(what, sizeof(what), "match with %.0f%% of the model in view, not moved", 100 * coverage);
		ViewLog(what, slot);
	} else if (best >= 0.6) {
		gOverlay.offX = gViewShiftX;
		gOverlay.offY = gViewShiftY;
		ViewLog("matched", slot);
	} else {
		ViewLog("match too weak, not moved", slot);
	}
	LeaveCriticalSection(&gOverlayLock);
}

// Runs the queued job and marks it done (a button may be waiting on it),
// unless another was queued meanwhile.
static void FinishViewJob(const OverlayState& st)
{
	const int job = gViewJob, slot = gViewJobSlot;
	const DWORD at = gViewJobAt;
	RunViewJob(st);
	EnterCriticalSection(&gOverlayLock);
	if (gViewJob == job && gViewJobSlot == slot && gViewJobAt == at)
		gViewJob = 0;
	LeaveCriticalSection(&gOverlayLock);
}

// Each overlay step: runs a queued job. Recording uses the first capture
// taken after it was asked for (the button that asked waits, so nothing it
// shows afterwards gets in). Matching waits until the view has settled (no
// drag, the model's pixel count steady for 300 ms, after the snap
// animation).
static void ViewJobStep(const OverlayState& st)
{
	if (!gViewJob)
		return;
	const DWORD now = GetTickCount();
	if (gViewJob == 1) {
		const bool fresh = static_cast<int>(gLastFrameAt - gViewJobAt) > 100 || now - gLastFrameAt > 250;
		if ((now - gViewJobAt >= 150 && fresh) || now - gViewJobAt > 1500)
			FinishViewJob(st);
		return;
	}
	if (Dragging() || fabs(gModelPixels - gViewLastCount) > 0.002 * (gModelPixels + 100)) {
		gViewLastCount = gModelPixels;
		gViewSettledAt = now;
		if (now - gViewJobAt < 5000)
			return;
	}
	if (now - gViewSettledAt < 300 || now - gViewJobAt < 400)
		return;
	FinishViewJob(st);
}

// Each overlay step: keeps the showing view's silhouette current. It was
// recorded once, when the view was lined up, and the model grows after
// that: the DeathClaw's Front and Left silhouettes held only the arm when
// the legs were there (build 153 looked at the hand for the crotch, the
// only part 3D Auto Track knew of). With the camera on the view and still,
// no menu open and no job queued, every cell the canvas and ZBrush's depth
// agree on is written into the saved silhouette, except round the cursor (the brush circle is
// not the model). Only when the saved model lines up with the canvas as it
// is (85% of its cells seen on the canvas are model there), so a view whose
// image has slid off the model is left alone. At most every 2 s.
static void ViewRefreshStep(const OverlayState& st)
{
	static DWORD lastAt = 0, settledAt = 0;
	static double lastCount = -1;
	const DWORD now = GetTickCount();
	if (Dragging() || fabs(gModelPixels - lastCount) > 0.002 * (gModelPixels + 100)) {
		lastCount = gModelPixels;
		settledAt = now;
		return;
	}
	// Only snapped to the view (gActiveView stays its slot while turning away
	// freely), and only with ZBrush's depth to tell the model from what is
	// drawn over it (see SampleSilhouette).
	const int c = gActiveView;
	double empty;
	if (now - settledAt < 500 || now - lastAt < 2000 || gViewJob || c < 0 || c >= kDefaultView || gViewAway || !DepthFound(empty) ||
			gKeyShare.empty() || st.ratio <= 0)
		return;
	View& v = gViews[c];
	if (!v.used || v.gw <= 0 || v.mask.size() != static_cast<size_t>(v.gw) * v.gh)
		return;
	lastAt = now;
	std::vector<unsigned char> cur;
	SampleSilhouette(st, st.offX, st.offY, v, cur);
	// The cursor's surroundings in image space, left out.
	POINT cp;
	double cu = 0, cv = 0, cr = -1;
	if (GetCursorPos(&cp) && st.pixelsPerDoc > 0) {
		const double k = st.pixelsPerDoc;
		cu = ((cp.x - st.screenX) / k - st.px) / st.ratio + st.ax + st.offX;
		cv = ((cp.y - st.screenY) / k - st.py) / st.ratio + st.ay + st.offY;
		cr = 160 / k / st.ratio;
	}
	auto nearCursor = [&](int i, int j) {
		const double du = v.u0 + (i + 0.5) * v.cell - cu, dv = v.v0 + (j + 0.5) * v.cell - cv;
		return cr > 0 && du * du + dv * dv < cr * cr;
	};
	int model = 0, kept = 0;
	for (int j = 0; j < v.gh; ++j)
		for (int i = 0; i < v.gw; ++i) {
			const size_t at = static_cast<size_t>(j) * v.gw + i;
			if (v.mask[at] == 2 && cur[at] && !nearCursor(i, j)) {
				++model;
				kept += cur[at] == 2;
			}
		}
	if (model < 200 || kept < model * 0.85)
		return;
	int changed = 0;
	for (int j = 0; j < v.gh; ++j)
		for (int i = 0; i < v.gw; ++i) {
			const size_t at = static_cast<size_t>(j) * v.gw + i;
			if (cur[at] && cur[at] != v.mask[at] && !nearCursor(i, j)) {
				v.mask[at] = cur[at];
				++changed;
			}
		}
	if (changed < 20)
		return;
	gExtents[c].data = nullptr;  // worked out again
	SaveMask(c);
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu silhouette of view %d refreshed from the canvas: %d cells changed (%.0f%% of the saved model still model)\n", now, c,
			changed, 100.0 * kept / model);
		fclose(f);
	}
}

// ---------------------------------------------------------------------------
// ZBrush's canvas depth, read from its memory. The canvas is 2.5D: every
// document pixel (pixol) keeps the depth of the surface drawn there, updated
// with every stroke, which is what 3D Auto Track needs at the middle of the
// screen, from any view and with no other view's silhouette. ZScript's
// PixolPick returns one value everywhere (0.366211 on the model and off it,
// nav_log), so the buffer is found instead: one allocation the document's
// size (width x height x bytes per pixel, the pixel maybe in a larger
// record, the image maybe at twice the size for antialiasing), where the
// empty canvas holds one value and the model, by the overlay's own mask,
// holds others that change smoothly.
// ---------------------------------------------------------------------------
struct DepthBuffer {
	bool ok = false;
	uintptr_t base = 0;  // the value of buffer pixel (0, 0)
	int scale = 1;       // buffer pixels per document pixel
	size_t pitch = 0, stride = 0;  // bytes per row and per pixel
	int type = 0;        // 0 float, 1 uint16, 2 int32, 3 double
	int w = 0, h = 0;
	double bg = 0;       // the empty canvas's value
	double score = 0;    // pixels it agreed with the mask on
	uintptr_t image = 0; // ZBrush's image object holding it, when found by it
};
static DepthBuffer gDepth;

static const int kDepthTypeSize[4] = {4, 2, 4, 8};

static double DepthValue(const unsigned char* p, int type)
{
	switch (type) {
	case 0: { float f; memcpy(&f, p, 4); return f; }
	case 1: { uint16_t u; memcpy(&u, p, 2); return u; }
	case 2: { int32_t i; memcpy(&i, p, 4); return i; }
	default: { double d; memcpy(&d, p, 8); return d; }
	}
}

static bool DepthSame(double a, double b)
{
	return fabs(a - b) <= 1e-6 * std::max(1.0, fabs(a));
}

int DepthRows::At(double x, double y)
{
	if (!gDepth.ok)
		return -1;
	const int bx = static_cast<int>(x * gDepth.scale), by = static_cast<int>(y * gDepth.scale);
	if (bx < 0 || by < 0 || bx >= gDepth.w || by >= gDepth.h)
		return -1;
	if (by != row) {
		row = by;
		const size_t n = static_cast<size_t>(gDepth.w - 1) * gDepth.stride + kDepthTypeSize[gDepth.type];
		data.resize(n);
		SIZE_T got = 0;
		ok = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(gDepth.base + by * gDepth.pitch), data.data(), n, &got) && got == n;
	}
	if (!ok)
		return -1;
	const double v = DepthValue(&data[static_cast<size_t>(bx) * gDepth.stride], gDepth.type);
	if (v != v)
		return -1;
	return !DepthSame(v, gDepth.bg) && fabs(v) < 1e6 ? 1 : 0;
}

static bool DepthFound(double& empty)
{
	empty = gDepth.bg;
	return gDepth.ok;
}

// The buffer's value at a document point; false off the buffer or unreadable.
static bool DepthAtDoc(double x, double y, double& v)
{
	if (!gDepth.ok)
		return false;
	const int bx = static_cast<int>(x * gDepth.scale), by = static_cast<int>(y * gDepth.scale);
	if (bx < 0 || by < 0 || bx >= gDepth.w || by >= gDepth.h)
		return false;
	unsigned char raw[8];
	SIZE_T got = 0;
	const uintptr_t at = gDepth.base + by * gDepth.pitch + bx * gDepth.stride;
	const int n = kDepthTypeSize[gDepth.type];
	if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(at), raw, n, &got) || got != static_cast<SIZE_T>(n))
		return false;
	v = DepthValue(raw, gDepth.type);
	return v == v;
}

// The surface round a document point from ZBrush's canvas depth, as
// SurfaceDepth works it out from silhouettes: the model's pixels within
// reach, averaged with weights falling smoothly to nothing at the reach. In
// document pixels, like x and y: 0 at the plane through the tool's middle,
// negative towards the camera (x64dbg, a model drawn in Front: -9 at its
// outline to -167 at its middle, the empty canvas 35840). width is the
// model's width across the rows round the point (their median), standing in
// for the part's thickness, which the canvas does not hold.
//
// Only a plane that shows what the screen shows is read: ZBrush redraws the
// plane in passes, and a layout that catches a pass before it reaches the
// middle read a handful of pixels (2 to 53 of about 430, build 169) whose
// average was another depth, frame after frame. So each point in reach is
// read only where the overlay's capture (gKeyShare, the frame ZBrush shows)
// is sure it is the model, and the plane must have the model at most of
// them; the depth is the average over those it has. A plane mid-pass, empty
// (ZBrush's copy plane is cleared while the view moves) or from another pose
// fails, and the caller keeps the last reading. kp: overlay pixels per
// document pixel.
static bool CanvasDepthIn(double x, double y, double reach, double kp, double& z, double& width, int& samples)
{
	samples = 0;
	width = 0;
	auto model = [&](double px, double py, double& v) {
		return DepthAtDoc(px, py, v) && !DepthSame(v, gDepth.bg) && fabs(v) < 1e6;
	};
	// The capture's verdict at a document point: 1 model, 0 canvas, -1 not sure.
	auto screen = [&](double px, double py) {
		const int sx = static_cast<int>(px * kp), sy = static_cast<int>(py * kp);
		if (sx < 0 || sy < 0 || sx >= gKeyW || sy >= gKeyH || gKeyShare.size() < static_cast<size_t>(gKeyW) * gKeyH)
			return -1;
		const int k = gKeyShare[static_cast<size_t>(sy) * gKeyW + sx];
		return k <= 15 ? 1 : k >= 240 ? 0 : -1;
	};
	const double step = std::max(1.0, reach / 12);
	double sum = 0, weights = 0;
	int shown = 0;
	std::vector<double> seen;  // every point's value, for the second read
	for (double dy = -reach; dy <= reach; dy += step)
		for (double dx = -reach; dx <= reach; dx += step) {
			const double d2 = (dx * dx + dy * dy) / (reach * reach);
			if (d2 >= 1 || screen(x + dx, y + dy) != 1)
				continue;
			++shown;
			double v;
			const bool m = model(x + dx, y + dy, v);
			seen.push_back(m ? v : 1e300);
			if (!m)
				continue;
			const double w = (1 - d2) * (1 - d2);
			sum += w * v;
			weights += w;
			++samples;
		}
	if (shown < 10 || samples < shown * 0.8 || weights <= 0) {
		++gCanvasUncovered;
		return false;
	}
	// Read only while ZBrush is not writing it. It draws a frame part by
	// part (build 170: the reading went 250, 367, 251, 369 frame after
	// frame with every point round the middle covered, the middle -1930 or
	// -2420: the body behind the head, then the head drawn over it), so a
	// plane that covers what the screen shows may still be unfinished. The
	// points read again 3 ms on must all be the same.
	LARGE_INTEGER qf, t0, t;
	QueryPerformanceFrequency(&qf);
	QueryPerformanceCounter(&t0);
	do {
		YieldProcessor();
		QueryPerformanceCounter(&t);
	} while (t.QuadPart - t0.QuadPart < qf.QuadPart * 3 / 1000);
	size_t i = 0;
	for (double dy = -reach; dy <= reach; dy += step)
		for (double dx = -reach; dx <= reach; dx += step) {
			const double d2 = (dx * dx + dy * dy) / (reach * reach);
			if (d2 >= 1 || screen(x + dx, y + dy) != 1)
				continue;
			double v;
			const bool m = model(x + dx, y + dy, v);
			if (i >= seen.size() || (m ? v : 1e300) != seen[i]) {
				++gCanvasDrawing;
				return false;
			}
			++i;
		}
	++gCanvasUsed;
	z = sum / weights;
	// The model's run across each row within half the reach, through the
	// model pixel nearest the point's column; the median of them.
	std::vector<double> runs;
	double v;
	for (double dy = -reach / 2; dy <= reach / 2; dy += std::max(1.0, reach / 6))
		for (int r = 0; r <= reach; ++r) {
			bool found = false;
			for (int side : {-1, 1}) {
				const double at = x + side * r, row = y + dy;
				if (!model(at, row, v))
					continue;
				double lo = at, hi = at;
				while (hi - lo < 8 * reach && model(lo - 1, row, v))
					lo -= 1;
				while (hi - lo < 8 * reach && model(hi + 1, row, v))
					hi += 1;
				runs.push_back(hi - lo + 1);
				found = true;
				break;
			}
			if (found)
				break;
		}
	if (!runs.empty()) {
		std::sort(runs.begin(), runs.end());
		width = runs[runs.size() / 2];
	}
	return true;
}

// ZBrush keeps two planes: one redrawn as the view moves, one a copy it
// clears when a move starts and fills when it ends (watching from outside).
// The one in use first, then the other; one that fits is kept.
static bool CanvasDepth(double x, double y, double reach, double kp, double& z, double& width, int& samples)
{
	samples = 0;
	width = 0;
	if (!gDepth.ok || reach <= 0 || kp <= 0)
		return false;
	return CanvasDepthIn(x, y, reach, kp, z, width, samples);
}

// Document points the overlay is sure about: off the model (background) and
// on it, spread over the viewport.
struct DepthSample { int x, y; bool model; };

static std::vector<DepthSample> DepthSamples(const OverlayState& st, int want)
{
	std::vector<DepthSample> out;
	if (gKeyShare.empty() || st.pixelsPerDoc <= 0)
		return out;
	int vx0, vy0, vx1, vy1;
	ViewportRect(gKeyW, gKeyH, vx0, vy0, vx1, vy1);
	const int step = std::max(2, static_cast<int>(sqrt(static_cast<double>(vx1 - vx0) * (vy1 - vy0) / std::max(1, want))));
	for (int y = vy0 + step / 2; y < vy1; y += step)
		for (int x = vx0 + step / 2; x < vx1; x += step) {
			// Sure: the pixel and its neighbours two away all alike (anything
			// drawn over the canvas, 128, is not).
			bool sure = true;
			const int k0 = gKeyShare[static_cast<size_t>(y) * gKeyW + x];
			if (k0 > 15 && k0 < 240)
				continue;
			for (int d = -2; d <= 2 && sure; d += 4)
				for (int e = 0; e < 2 && sure; ++e) {
					const int xx = x + (e ? d : 0), yy = y + (e ? 0 : d);
					if (xx < 0 || yy < 0 || xx >= gKeyW || yy >= gKeyH)
						continue;
					const int k = gKeyShare[static_cast<size_t>(yy) * gKeyW + xx];
					sure = (k0 <= 15) == (k <= 15) && (k <= 15 || k >= 240);
				}
			if (sure)
				out.push_back({static_cast<int>(x / st.pixelsPerDoc), static_cast<int>(y / st.pixelsPerDoc), k0 <= 15});
		}
	return out;
}

static void DepthLog(const char* what)
{
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu canvas depth %s\n", GetTickCount(), what);
		fclose(f);
	}
}

static bool ReadOwn(uintptr_t at, void* out, size_t n)
{
	SIZE_T got = 0;
	return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(at), out, n, &got) && got == n;
}


// ---------------------------------------------------------------------------
// The model's surface, from ZBrush's finished frames only, kept as points in
// model units (G: from the model's pivot along the model's axes, as the
// canvas shows them at zoom 1), so the camera's pan, zoom and rotation only
// change how it is looked up: from any angle, with or without an image for
// the view the camera is in (builds 172-174 kept one view's image space, and
// tracked only in a snapped view with an image).
// ZBrush keeps two depth planes: it draws into one, part by part, almost all
// the time the view moves, and copies a finished frame into the other, which
// it clears as soon as it draws again (watching both from outside, 100 ms
// apart). The two alike, with the model in them, is a finished frame. Each
// pixel of it is a point of the surface: (x - pivot x) / zoom along the
// camera's right, (y - pivot y) / zoom along its down, DepthZ towards it.
// One point is kept a cell of kCloudCell model units,
// the latest frame's; a point a finished frame shows in front of what it
// sees, or where it sees no model, is gone (an edit, a part moved).
// ---------------------------------------------------------------------------
struct CloudPoint {
	uint64_t key;
	float p[3];
};
static std::vector<CloudPoint> gCloud;
static std::unordered_map<uint64_t, uint32_t> gCloudAt;
static const double kCloudCell = 2;
static int gCloudVersion = 0;  // changes with every frame taken in

static bool CloudHas()
{
	return !gCloud.empty();
}

// A line along the model's X axis through g, shot through the points of the
// surface: the middle of where it enters and leaves the model (the nearest
// and farthest points within 3 cells of the line). False with points on
// fewer than two cells of it.
static bool SymmetryMid(const double g[3], double& mid)
{
	const double r = 3 * kCloudCell;
	double lo = 1e30, hi = -1e30;
	int n = 0;
	for (const CloudPoint& c : gCloud) {
		if (fabs(c.p[1] - g[1]) > r || fabs(c.p[2] - g[2]) > r)
			continue;
		lo = std::min(lo, static_cast<double>(c.p[0]));
		hi = std::max(hi, static_cast<double>(c.p[0]));
		++n;
	}
	if (n < 2 || hi - lo < 2 * kCloudCell)
		return false;
	mid = (lo + hi) * 0.5;
	return true;
}

static uint64_t CloudKey(const double p[3])
{
	uint64_t k = 0;
	for (int t = 0; t < 3; ++t)
		k = k << 21 | (static_cast<uint64_t>(static_cast<int64_t>(floor(p[t] / kCloudCell)) + (1 << 20)) & 0x1FFFFF);
	return k;
}

static void CloudErase(uint32_t i)
{
	gCloudAt.erase(gCloud[i].key);
	if (i + 1 != gCloud.size()) {
		gCloud[i] = gCloud.back();
		gCloudAt[gCloud[i].key] = i;
	}
	gCloud.pop_back();
}

// The model's pivot depth as ZBrush holds it now: TransformGet's z position
// (D+0x860). It moves as the model turns (373 to 725 over one turn, build
// 195) and goes to 0 when a view is snapped to.
static bool PivotDepth(const OverlayState&, double& z)
{
	if (gTesting) {
		z = gTestCam.pivot;
		return true;
	}
	double pos[3], sc[3], m[9];
	if (!zbn::Camera(pos, sc, m) || !(fabs(pos[2]) < 1e6))
		return false;
	z = pos[2];
	return true;
}

// For the layout: the pivot read now, else the last read (during a move, a
// frame behind at most). Frames take only a fresh read (DepthMapStep): build
// 195 kept 729 through a snap to Front that put it to 0, and the points from
// those frames sat 275 in front of the face.
static bool LiveCam(const OverlayState& st, const double d[3][3], Cam& c)
{
	memcpy(c.d, d, sizeof c.d);
	c.px = st.px;
	c.py = st.py;
	c.r = st.ratio;
	c.cx = st.docW * 0.5;
	c.cy = st.docH * 0.5;
	c.invD = ProjInvD(st.docW, st.docH, st.ratio);
	static double kept = 0;
	static bool have = false;
	double p;
	if (PivotDepth(st, p)) {
		kept = p;
		have = true;
	}
	c.pivot = kept;
	return have && c.r > 0;
}

static void CamPoint(const Cam& c, double x, double y, double z, double g[3])
{
	CamUnproject(c, x, y, z, c.invD, g);
}

// A finished frame kept for measuring and rebuilding: its camera and its
// depth plane at half size.
struct FrameRec {
	Cam cam;
	float bg;
	int w, h;  // the half-size plane's
	std::vector<float> plane;
	bool Model(int x, int y, float& v) const
	{
		if (x < 0 || y < 0 || x >= w || y >= h)
			return false;
		v = plane[static_cast<size_t>(y) * w + x];
		return v != bg && fabs(v) < 1e6;
	}
	bool Inside(double x, double y) const
	{
		return x >= 0 && y >= 0 && x < 2 * w && y < 2 * h;
	}
};
static std::vector<FrameRec> gFrames;  // at most kFrames, from different angles
static const size_t kFrames = 6;

// A frame into the points: those it shows to be gone (where it sees no
// model, or in front of the surface it sees, by more than a cell) out, then
// its own in. Counts for the log. A frame that finds over a quarter of the
// points it sees gone (at least 2000 seen) is out of step with the camera
// read with it and is not taken: false. (Build 179 took a frame of two
// cleared planes, alike and empty, during a turn, and lost 27025 points.)
static bool CloudIngest(const FrameRec& f, size_t& added, size_t& gone, size_t& modelPx)
{
	added = gone = modelPx = 0;
	const Cam& c = f.cam;
	auto goneAt = [&](uint32_t i, bool& seen) {
		double x, y, z;
		seen = CamProject(c, gCloud[i].p, c.invD, x, y, z) && f.Inside(x, y);
		if (!seen)
			return false;
		float v;
		const bool model = f.Model(static_cast<int>(x / 2), static_cast<int>(y / 2), v);
		return !model || z > DepthZ(c, v) + 2 * kCloudCell;
	};
	size_t seenCount = 0, goneCount = 0;
	for (uint32_t i = 0; i < gCloud.size(); ++i) {
		bool seen;
		goneCount += goneAt(i, seen);
		seenCount += seen;
	}
	if (seenCount >= 2000 && goneCount * 4 > seenCount) {
		gone = goneCount;
		return false;
	}
	for (uint32_t i = 0; i < gCloud.size();) {
		bool seen;
		if (goneAt(i, seen)) {
			CloudErase(i);
			++gone;
		} else {
			++i;
		}
	}
	// Every half-size pixel, or every few when a cell spans several.
	const int step = std::max(1, static_cast<int>(kCloudCell * c.r / 4));
	for (int y = 0; y < f.h; y += step)
		for (int x = 0; x < f.w; x += step) {
			float v;
			if (!f.Model(x, y, v))
				continue;
			++modelPx;
			double p[3];
			CamUnproject(c, 2 * x + 1, 2 * y + 1, DepthZ(c, v), c.invD, p);
			const uint64_t k = CloudKey(p);
			const auto it = gCloudAt.find(k);
			CloudPoint* cp;
			if (it != gCloudAt.end()) {
				cp = &gCloud[it->second];
			} else {
				gCloudAt[k] = static_cast<uint32_t>(gCloud.size());
				gCloud.push_back({k, {0, 0, 0}});
				cp = &gCloud.back();
				++added;
			}
			for (int t = 0; t < 3; ++t)
				cp->p[t] = static_cast<float>(p[t]);
		}
	modelPx *= static_cast<size_t>(step) * step * 4;
	return true;
}

// A frame with Persp on, its depth from ZBrush's eye (TakeFrame), checked
// against the points it shows: each half-size pixel's nearest point, value +
// zoom * z / (1 - z * invD) there, and the band two points' cells wide that
// holds most of them (where the points have a gap or spill past an outline a
// pixel pairs one surface's value with another's point). False when over 30%
// agree on a value over two cells from the eye's: ZBrush's depth then follows
// something else (a pivot not 0 is not yet seen in Persp), and the frame is
// not taken. Logged at most every 2 s, and whenever it is not taken.
static bool PerspCheck(const FrameRec& f, double pivotRead)
{
	const Cam& c = f.cam;
	const double invD = c.invD;
	// Each point over the half-size pixels its cell covers drawn at its depth:
	// zoomed in, the points sit pixels apart, and a pixel between them would
	// get a point from the far side.
	std::vector<float> nearest(f.plane.size(), -1e30f);
	for (const CloudPoint& p : gCloud) {
		double x, y, z;
		if (!CamProject(c, p.p, invD, x, y, z) || !f.Inside(x, y))
			continue;
		const int r = static_cast<int>(kCloudCell * c.r / (1 - z * invD) / 4);
		const int i = static_cast<int>(x / 2), j = static_cast<int>(y / 2);
		for (int jj = std::max(0, j - r); jj <= std::min(f.h - 1, j + r); ++jj)
			for (int ii = std::max(0, i - r); ii <= std::min(f.w - 1, i + r); ++ii) {
				float& n = nearest[static_cast<size_t>(jj) * f.w + ii];
				n = std::max(n, static_cast<float>(z));
			}
	}
	std::vector<double> c0;
	for (int y = 0; y < f.h; ++y)
		for (int x = 0; x < f.w; ++x) {
			const double z = nearest[static_cast<size_t>(y) * f.w + x];
			float v;
			if (z > -1e29 && f.Model(x, y, v))
				c0.push_back(v + c.r * z / (1 - z * invD));
		}
	double C = 0, share = 0;
	size_t in = 0;
	if (c0.size() >= 500) {
		std::sort(c0.begin(), c0.end());
		const double band = 2 * kCloudCell * c.r;
		size_t from = 0;
		for (size_t i = 0, j = 0; j < c0.size(); ++j) {
			while (c0[j] - c0[i] > band)
				++i;
			if (j - i + 1 > in) {
				in = j - i + 1;
				from = i;
			}
		}
		C = c0[from + in / 2];
		share = static_cast<double>(in) / c0.size();
	}
	const bool against = in >= 500 && share >= 0.3 && fabs(C - c.pivot) > 2 * kCloudCell * c.r;
	static DWORD loggedAt = 0;
	if (against || GetTickCount() - loggedAt > 2000) {
		loggedAt = GetTickCount();
		char line[300];
		if (in >= 500)
			snprintf(line, sizeof line, "Persp frame %s: value at depth 0 %.2f from the eye (%.2f, pivot %.3f), the points' %.2f (%.0f%% of %zu pixels within 2 cells), zoom %.5f",
				against ? "not taken, the points put its depth elsewhere" : "taken", c.pivot, c.r / invD, pivotRead, C, 100 * share, c0.size(), c.r);
		else
			snprintf(line, sizeof line, "Persp frame taken: value at depth 0 %.2f from the eye (%.2f, pivot %.3f), too few points to check it (%zu pixels), zoom %.5f",
				c.pivot, c.r / invD, pivotRead, c0.size(), c.r);
		DepthLog(line);
	}
	return !against;
}

// Each overlay step: a finished frame, when there is a new one, into the
// points; and the cells laid out again when the camera turns (the layout is
// otherwise asked for only when the pan or zoom changes).
static void TakeFrame(const OverlayState& st, const double d[3][3], const std::vector<float>& planeA, int w, int h, DWORD now);

static void DepthMapStep(const OverlayState& st)
{
	// ZBrush's projection each step, whatever else happens: its records found
	// and each Persp switch logged as it is made (build 209 read it only for a
	// frame or a PureRef layout, and a session in Classic with no pan, so no
	// pivot and no frame, never looked).
	ProjInvD(st.docW, st.docH, st.ratio);
	double d[3][3];
	if (!CameraAxes(d)) {
		const int c = gActiveView;
		if (c < 0 || c >= kDefaultView || gViewAway)
			return;
		ViewAxes(c, d);
	}
	// The camera still for a quarter second before a frame is taken: ZBrush
	// moves its camera before it starts drawing, and a frame read in that gap
	// is the old view under the new camera (build 181: the first frame, read
	// 360 ms into a pan, went in where nothing could check it, and every
	// right frame after it was turned down as out of step).
	static DWORD cameraMovedAt = 0;
	{
		static double lastD[3][3] = {}, lastCam[3] = {};
		bool turned = false;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				turned = turned || fabs(d[i][j] - lastD[i][j]) > 1e-4;
		const bool moved = st.px != lastCam[0] || st.py != lastCam[1] || st.ratio != lastCam[2];
		if (turned || moved) {
			memcpy(lastD, d, sizeof lastD);
			lastCam[0] = st.px;
			lastCam[1] = st.py;
			lastCam[2] = st.ratio;
			cameraMovedAt = GetTickCount();
		}
		if (turned) {
			EnterCriticalSection(&gOverlayLock);
			gRedrawPending = true;
			LeaveCriticalSection(&gOverlayLock);
		}
	}
	zbn::Img planeAImg, planeBImg;
	if (!gDepth.ok || st.ratio <= 0 || GetTickCount() - cameraMovedAt < 250 || !zbn::Depth(planeAImg) || !zbn::LayerDepth(planeBImg) ||
		planeAImg.w != planeBImg.w || planeAImg.h != planeBImg.h || planeAImg.stride != planeAImg.w * 4 || planeBImg.stride != planeBImg.w * 4)
		return;
	const int w = planeAImg.w, h = planeAImg.h;
	const uintptr_t a = reinterpret_cast<uintptr_t>(planeAImg.px), b = reinterpret_cast<uintptr_t>(planeBImg.px);
	// First 16 rows of each: alike, and the model in them (or a full look
	// at most every quarter second, for a model the rows miss).
	static std::vector<float> rowA, rowB, planeA, planeB;
	static DWORD lastFull = 0;
	rowA.resize(w);
	rowB.resize(w);
	bool model = false;
	for (int i = 0; i < 16; ++i) {
		const size_t at = static_cast<size_t>((2 * i + 1) * h / 32) * w * 4;
		if (!ReadOwn(a + at, rowA.data(), w * 4) || !ReadOwn(b + at, rowB.data(), w * 4) || memcmp(rowA.data(), rowB.data(), w * 4))
			return;
		for (int x = 0; x < w && !model; x += 4)
			model = rowA[x] != rowA[0] && fabs(rowA[x]) < 1e6;
	}
	const DWORD now = GetTickCount();
	if (!model && now - lastFull < 250)
		return;
	lastFull = now;
	const size_t n = static_cast<size_t>(w) * h;
	planeA.resize(n);
	planeB.resize(n);
	if (!ReadOwn(a, planeA.data(), n * 4) || !ReadOwn(b, planeB.data(), n * 4) || memcmp(planeA.data(), planeB.data(), n * 4))
		return;
	TakeFrame(st, d, planeA, w, h, now);
}

// A finished frame (ZBrush's depth plane, w x h, read with the camera st and
// axes d) into the points. The test suite calls it with planes rendered from
// a model.
static void TakeFrame(const OverlayState& st, const double d[3][3], const std::vector<float>& planeA, int w, int h, DWORD now)
{
	const size_t n = static_cast<size_t>(w) * h;
	// The empty value: the most common of a sparse sample (ZBrush changes it,
	// 24000 then 35840).
	std::vector<float> s;
	for (size_t i = 0; i < n; i += n / 2048 + 1)
		s.push_back(planeA[i]);
	std::sort(s.begin(), s.end());
	float bg = s[0];
	size_t most = 0;
	for (size_t i = 0, run = 0; i < s.size(); ++i) {
		run = i && s[i] == s[i - 1] ? run + 1 : 1;
		if (run > most) {
			most = run;
			bg = s[i];
		}
	}
	// The pivot read with the frame, never one held from before (PivotDepth).
	double pivot;
	if (!PivotDepth(st, pivot))
		return;
	const double invD = ProjInvD(st.docW, st.docH, st.ratio);
	// Not without ZBrush's projection record: whether Persp is on is then
	// unknown, and a Persp frame read as flat puts its points wrong (build
	// 214, its record turned down at zoom 2.35: frame after frame refused as
	// out of step, the points started again twice).
	if (!gTesting && !zbn::S().ok) {
		static DWORD loggedAt = 0;
		if (GetTickCount() - loggedAt > 10000) {
			loggedAt = GetTickCount();
			DepthLog("frame not taken: ZBrush's projection record is not found, so whether Persp is on is not known");
		}
		return;
	}
	// The same frame as last time, seen again: nothing new.
	uint64_t key = 1469598103934665603ull;
	auto mix = [&](const void* p, size_t len) {
		for (size_t i = 0; i < len; ++i)
			key = (key ^ static_cast<const unsigned char*>(p)[i]) * 1099511628211ull;
	};
	for (size_t i = 0; i < n; i += 61)
		mix(&planeA[i], 4);
	const double cam[4] = {st.px, st.py, st.ratio, pivot};
	mix(cam, sizeof cam);
	mix(d, sizeof(double) * 9);
	static uint64_t lastKey = 0;
	if (key == lastKey)
		return;
	lastKey = key;
	// Kept at half size: the frame from this angle (within 20 degrees) it
	// replaces, else a new angle, the oldest dropped past kFrames.
	FrameRec f;
	memcpy(f.cam.d, d, sizeof f.cam.d);
	f.cam.px = st.px;
	f.cam.py = st.py;
	f.cam.r = st.ratio;
	f.cam.pivot = pivot;
	f.cam.cx = w * 0.5;
	f.cam.cy = h * 0.5;
	f.bg = bg;
	f.w = w / 2;
	f.h = h / 2;
	f.plane.resize(static_cast<size_t>(f.w) * f.h);
	for (int y = 0; y < f.h; ++y)
		for (int x = 0; x < f.w; ++x)
			f.plane[static_cast<size_t>(y) * f.w + x] = planeA[static_cast<size_t>(2 * y + 1) * w + 2 * x + 1];
	// No model in it (ZBrush clears both planes when a turn starts, and two
	// cleared planes are alike too): not a finished frame.
	size_t modelHalf = 0;
	for (float v : f.plane)
		modelHalf += v != bg && fabs(v) < 1e6;
	if (modelHalf < 200)
		return;
	// Persp: ZBrush's value at depth 0 is its pivot less twice the eye's
	// distance, E = zoom / invD (dumps at zooms 0.91, 1 and 2.33).
	if (invD > 0) {
		f.cam.invD = invD;
		f.cam.pivot = pivot - 2 * st.ratio / invD;
		if (!PerspCheck(f, pivot))
			return;
	}
	size_t added = 0, gone = 0, modelPx = 0;
	static int rejected = 0;
	if (!CloudIngest(f, added, gone, modelPx)) {
		// Three in a row: the points are what is out of step (the model
		// replaced, say), and start again from this frame.
		const bool restart = ++rejected >= 3;
		char line[200];
		snprintf(line, sizeof line, "finished frame %s: it finds %zu of the points it sees gone", restart ? "taken alone, the points started again" : "not taken (out of step with the camera)", gone);
		DepthLog(line);
		if (!restart)
			return;
		gCloud.clear();
		gCloudAt.clear();
		gFrames.clear();
		CloudIngest(f, added, gone, modelPx);
	}
	rejected = 0;
	for (size_t i = 0; i < gFrames.size(); ++i) {
		const double* a = gFrames[i].cam.d[2];
		if (a[0] * d[2][0] + a[1] * d[2][1] + a[2] * d[2][2] >= cos(20 * 3.14159265358979 / 180)) {
			gFrames.erase(gFrames.begin() + i);
			break;
		}
	}
	// Each kept frame saved for working out offline how the planes, the
	// pivot and the rotation fit (build 177: the best depth scale and
	// perspective still left 34-62% of points impossible between angles):
	// Jef_Data\frames\frame<n>.txt, the camera and every value it was taken
	// from, and frame<n>.bin, the half-size plane.
	if (!gTesting) {
		static int saved = 0;
		const std::wstring dir = DataFolder() + L"frames\\";
		CreateDirectoryW(dir.c_str(), nullptr);
		const int n = saved++ % 16;
		if (FILE* t = _wfopen((dir + L"frame" + std::to_wstring(n) + L".txt").c_str(), L"wb")) {
			fprintf(t, "tick %lu\nsize %d %d\nempty %.9g\npivot %.9g\nzoom %.9g\npos %.9g %.9g\ncentre %.9g %.9g\ndoc %.9g %.9g\noff %.9g %.9g\nanchorscale %.9g\n",
				now, f.w, f.h, f.bg, pivot, st.ratio, st.px, st.py, f.cam.cx, f.cam.cy, st.docW, st.docH, st.offX, st.offY, gAnchorScale);
			if (invD > 0)
				fprintf(t, "persp invD %.9g eye %.9g value at depth 0 %.9g\n", invD, st.ratio / invD, f.cam.pivot);
			fprintf(t, "axes %.9g %.9g %.9g  %.9g %.9g %.9g  %.9g %.9g %.9g\n", d[0][0], d[0][1], d[0][2], d[1][0], d[1][1], d[1][2], d[2][0], d[2][1], d[2][2]);
			fclose(t);
		}
		if (FILE* b = _wfopen((dir + L"frame" + std::to_wstring(n) + L".bin").c_str(), L"wb")) {
			fwrite(f.plane.data(), 4, f.plane.size(), b);
			fclose(b);
		}
	}
	gFrames.push_back(std::move(f));
	if (gFrames.size() > kFrames)
		gFrames.erase(gFrames.begin());
	++gCloudVersion;
	static DWORD lastLog = 0;
	if (now - lastLog > 5000) {
		lastLog = now;
		char line[300];
		snprintf(line, sizeof line, "finished frame into the model's points: %zu model pixels, %zu points new, %zu gone, %zu in all, %zu angles kept; empty %g, pivot %.3f, zoom %.5f, towards the camera %+.3f %+.3f %+.3f",
			modelPx, added, gone, gCloud.size(), gFrames.size(), bg, pivot, st.ratio, d[2][0], d[2][1], d[2][2]);
		DepthLog(line);
	}
	// The cells are laid out again with it.
	EnterCriticalSection(&gOverlayLock);
	gRedrawPending = true;
	LeaveCriticalSection(&gOverlayLock);
}

// The surface round the camera's ray through a document point (x, y), from
// the points: each point seen from the camera (Cam, with the measured depth
// scale and perspective), the nearest in each bin of a grid round the point
// (bins in model units at each point's depth), then the bins within reach
// averaged with weights falling smoothly to nothing at the reach; thick, the
// width of the model's runs across the rows within reach, weighted the same
// way (a row whose run changes part, an arm crossing it, moves it by its
// small share: build 172's median of 7 rows moved the cell 50 px for 20 px
// of panning), standing in for the part's thickness. In model units,
// front towards the camera. False with fewer than 10 bins of the model in
// reach. The last answer is kept for the same question (each cell asks).
static bool CloudDepth(const Cam& c, double qx, double qy, double reach, double& front, double& thick, int& samples)
{
	samples = 0;
	thick = 0;
	if (gCloud.empty() || reach <= 0 || c.r <= 0)
		return false;
	static double lastQ[18] = {};
	static int lastVersion = -1, lastSamples = 0;
	static double lastFront = 0, lastThick = 0;
	static bool lastOk = false;
	const double q[18] = {qx, qy, reach, c.px, c.py, c.r, c.cx, c.cy, c.invD, c.d[0][0], c.d[0][1], c.d[0][2], c.d[1][0], c.d[1][1], c.d[1][2], c.d[2][0], c.d[2][1], c.d[2][2]};
	if (lastVersion == gCloudVersion && !memcmp(q, lastQ, sizeof q)) {
		front = lastFront;
		thick = lastThick;
		samples = lastSamples;
		return lastOk;
	}
	memcpy(lastQ, q, sizeof q);
	lastVersion = gCloudVersion;
	// Bins a fortieth of the reach (builds 172-198: a twelfth, 16 units at
	// zoom 1, which put the window's middle on the profile seen side on
	// 70-90 units off the surface), at least two and a half of the points'
	// cells: at one cell the near surface has gaps, and a bin in one shows the
	// far side of the head (400 units off zoomed in, dll\test).
	const double b = std::max(2.5 * kCloudCell, reach / 40);
	const int nu = static_cast<int>(ceil(3 * reach / b)), nv = static_cast<int>(ceil(reach / b));
	const int gw = 2 * nu + 1, gh = 2 * nv + 1;
	// The points in bands, one per core, each into its own grid (up to 180,000
	// points with six angles kept, every layout the camera moves). Each bin
	// keeps its nearest point where it is, not at the bin's middle: where the
	// surface turns away (the forehead seen side on) the nearest of a bin
	// sits half a bin to the camera's side, and taken at the middle put the
	// surface 10-60 units in front of the ray's (dll\test).
	struct Bin { float z, u, v; };
	static std::vector<Bin> grid;
	static std::vector<std::vector<Bin>> bandGrids;
	const size_t cells = static_cast<size_t>(gw) * gh;
	grid.assign(cells, Bin{-1e30f, 0, 0});
	const int n = static_cast<int>(gCloud.size());
	const int bands = std::max(1, std::min(static_cast<int>(std::max(1u, std::thread::hardware_concurrency())), n / 8192));
	bandGrids.resize(bands);
	concurrency::parallel_for(0, bands, [&](int band) {
		std::vector<Bin>& bg = bandGrids[band];
		bg.assign(cells, Bin{-1e30f, 0, 0});
		for (int k = n * band / bands, end = n * (band + 1) / bands; k < end; ++k) {
			double x, y, z;
			if (!CamProject(c, gCloud[k].p, c.invD, x, y, z))
				continue;
			// Off the ray in model units at the point's own depth: in
			// perspective a part near the eye is drawn larger, and at the
			// pivot's depth its points would sit further apart than a bin (the
			// brow over the eye at x2.9, the eye found through the gaps:
			// dll\test).
			const double q = 1 - z * c.invD;
			const double su = (x - qx) * q / c.r, sv = (y - qy) * q / c.r;
			if (fabs(su) > 3 * reach || fabs(sv) > reach)
				continue;
			const long i = lround(su / b) + nu, j = lround(sv / b) + nv;
			if (i < 0 || j < 0 || i >= gw || j >= gh)
				continue;
			Bin& cell = bg[static_cast<size_t>(j) * gw + i];
			if (z > cell.z)
				cell = Bin{static_cast<float>(z), static_cast<float>(su), static_cast<float>(sv)};
		}
	});
	for (const auto& bg : bandGrids)
		for (size_t k = 0; k < cells; ++k)
			if (bg[k].z > grid[k].z)
				grid[k] = bg[k];
	auto at = [&](int i, int j) { return i >= 0 && j >= 0 && i < gw && j < gh && grid[static_cast<size_t>(j) * gw + i].z > -1e29f; };
	// The surface found last time, where the camera now sees it: while it is
	// still at the ray, the ray stays on it (see the seed below).
	static double prevG[3] = {};
	static bool havePrev = false;
	bool usePrev = false;
	double prevZ = 0;
	if (havePrev && !gTesting) {
		const float pg[3] = {static_cast<float>(prevG[0]), static_cast<float>(prevG[1]), static_cast<float>(prevG[2])};
		double px, py, pz;
		if (CamProject(c, pg, c.invD, px, py, pz)) {
			const double q = 1 - pz * c.invD;
			usePrev = hypot((px - qx) * q / c.r, (py - qy) * q / c.r) < 6 * b;
			prevZ = pz;
		}
	}
	// The surface where the ray meets it: a plane (depth = a + b du + c dv)
	// fitted to the bins round the ray, weighted falling smoothly to nothing
	// at the radius, the bins off it by over three cells (another part,
	// behind or in front) left out and the plane fitted again; its depth on
	// the ray. Within two and a half bins of the ray when 6 are there, else
	// six bins, else a third of the reach, else the whole reach (10 bins at
	// least). Builds
	// 172-198 averaged the bins over the reach, which leaned to the side with
	// more model: seen side on, the forehead's and chin's surface came out
	// 70-120 units off the ray's, and the front cell half its window off; a
	// third of the reach still took in the cheek for the lips seen side on,
	// 20-30 off (dll\test).
	auto plane = [&](double radius, double& depth) {
		// Only the surface the point nearest the ray is on: bins in front of
		// it or behind by more than 6 bins, and 3 units a unit away (steeper
		// than 72 degrees), are another part (the nose's edge over the eye
		// beyond it, seen at 60 degrees: 60-80 units off, dll\test).
		// Where the ray grazes a part's edge (the nose's, the cheek beyond
		// it), the bin nearest the ray is on one or the other as the camera
		// moves a pixel: build 218 found the nose and the cheek 60 units apart
		// in turn, frame by frame through a turn, and both cells jumped by a
		// fifth of their window. Of the bins within a bin and a half of the
		// ray, the one nearest the surface found last time is the seed.
		std::vector<char> out(cells, 0);
		const Bin* seed = nullptr;
		if (usePrev)
			for (size_t k = 0; k < cells; ++k)
				if (grid[k].z > -1e29f && grid[k].u * grid[k].u + grid[k].v * grid[k].v <= 2.25 * b * b && (!seed || fabs(grid[k].z - prevZ) < fabs(seed->z - prevZ)))
					seed = &grid[k];
		if (!seed)
			for (size_t k = 0; k < cells; ++k)
				if (grid[k].z > -1e29f && (!seed || grid[k].u * grid[k].u + grid[k].v * grid[k].v < seed->u * seed->u + seed->v * seed->v))
					seed = &grid[k];
		if (!seed)
			return 0;
		for (size_t k = 0; k < cells; ++k)
			if (grid[k].z > -1e29f && fabs(grid[k].z - seed->z) > 6 * b + 3 * hypot(grid[k].u - seed->u, grid[k].v - seed->v))
				out[k] = 1;
		int used = 0;
		for (int pass = 0; pass < 3; ++pass) {
			double m[3][4] = {};
			used = 0;
			for (int j = 0; j < gh; ++j)
				for (int i = 0; i < gw; ++i) {
					if (!at(i, j) || out[static_cast<size_t>(j) * gw + i])
						continue;
					const Bin& p = grid[static_cast<size_t>(j) * gw + i];
					const double du = p.u, dv = p.v, r2 = (du * du + dv * dv) / (radius * radius);
					if (r2 >= 1)
						continue;
					const double wgt = (1 - r2) * (1 - r2), x[3] = {1, du, dv}, z = p.z;
					for (int r = 0; r < 3; ++r) {
						for (int k = 0; k < 3; ++k)
							m[r][k] += wgt * x[r] * x[k];
						m[r][3] += wgt * x[r] * z;
					}
					++used;
				}
			if (used < 6)
				return used;
			// Gaussian elimination with partial pivoting.
			for (int col = 0; col < 3; ++col) {
				int piv = col;
				for (int r = col + 1; r < 3; ++r)
					if (fabs(m[r][col]) > fabs(m[piv][col]))
						piv = r;
				for (int k = 0; k < 4; ++k)
					std::swap(m[col][k], m[piv][k]);
				if (fabs(m[col][col]) < 1e-12)
					return 0;
				for (int r = 0; r < 3; ++r)
					if (r != col) {
						const double f = m[r][col] / m[col][col];
						for (int k = col; k < 4; ++k)
							m[r][k] -= f * m[col][k];
					}
			}
			const double a0 = m[0][3] / m[0][0], a1 = m[1][3] / m[1][1], a2 = m[2][3] / m[2][2];
			depth = a0;
			if (pass == 2)
				break;
			bool dropped = false;
			for (int j = 0; j < gh; ++j)
				for (int i = 0; i < gw; ++i) {
					if (!at(i, j) || out[static_cast<size_t>(j) * gw + i])
						continue;
					const Bin& p = grid[static_cast<size_t>(j) * gw + i];
					if (p.u * p.u + p.v * p.v >= radius * radius)
						continue;
					if (fabs(p.z - (a0 + a1 * p.u + a2 * p.v)) > 3 * b) {
						out[static_cast<size_t>(j) * gw + i] = 1;
						dropped = true;
					}
				}
			if (!dropped)
				break;
		}
		return used;
	};
	double depth = 0;
	samples = plane(2.5 * b, depth);
	if (samples < 6)
		samples = plane(6 * b, depth);
	if (samples < 6)
		samples = plane(reach / 3, depth);
	if (samples < 10)
		samples = plane(reach, depth);
	lastOk = samples >= 10 || (samples >= 6 && reach > 0);
	lastSamples = samples;
	if (!lastOk)
		return false;
	// No nearer or farther than the points at the ray (within a bin and a
	// half): at an outline the plane through the part's near side runs on
	// past its edge, in front of anything there (the nose's edge seen at 60
	// degrees, 80 units in front of it, dll\test).
	{
		float zLo = 1e30f, zHi = -1e30f;
		for (size_t k = 0; k < cells; ++k) {
			const Bin& p = grid[k];
			if (p.z > -1e29f && p.u * p.u + p.v * p.v <= 2.25 * b * b) {
				zLo = std::min(zLo, p.z);
				zHi = std::max(zHi, p.z);
			}
		}
		if (zHi >= zLo)
			depth = std::min<double>(zHi, std::max<double>(zLo, depth));
	}
	front = depth;
	CamPoint(c, qx, qy, front, prevG);
	havePrev = true;
	double runSum = 0, runWeights = 0;
	for (int j = 0; j < gh; ++j) {
		const double dv = (j - nv) * b, wgt = (1 - dv * dv / (reach * reach)) * (1 - dv * dv / (reach * reach));
		if (wgt <= 0 || fabs(dv) >= reach)
			continue;
		// The run through the model bin nearest the ray's column.
		for (int r = 0; r <= nv; ++r) {
			int hit = -1;
			if (at(nu - r, j))
				hit = nu - r;
			else if (at(nu + r, j))
				hit = nu + r;
			if (hit < 0)
				continue;
			int lo = hit, hi = hit;
			while (at(lo - 1, j))
				--lo;
			while (at(hi + 1, j))
				++hi;
			runSum += wgt * (hi - lo + 1) * b;
			runWeights += wgt;
			break;
		}
	}
	if (runWeights > 0)
		thick = runSum / runWeights;
	lastFront = front;
	lastThick = thick;
	return true;
}

// Waits (up to 2 s) for a queued recording to be done.
static void WaitViewRecord()
{
	for (int i = 0; i < 200 && gViewJob == 1; ++i)
		Sleep(10);
}



// ---------------------------------------------------------------------------
// ZBrush's rotation (D+0x8B0, ZbNative.h), so the DLL sees snaps to a view
// itself. A snapped view's matrix has only -1, 0 and 1 in it, which also
// identifies the view (RotCode).
// ---------------------------------------------------------------------------
static bool gRotSettled = true;
static DWORD gRotChangedAt = 0;
static double gRotLast[9];
static bool gRotHave = false, gRotMovedSinceSettled = false;

// The view's code: each entry rounded to -1, 0 or 1, packed base 3, or -1
// if the matrix is not axis-aligned (not a snapped view).
static int RotCode(const double* m)
{
	int code = 0;
	for (int i = 8; i >= 0; --i) {
		const double r = floor(m[i] + 0.5);
		if (fabs(m[i] - r) > 0.01 || r < -1 || r > 1)
			return -1;
		code = code * 3 + static_cast<int>(r) + 1;
	}
	return code;
}

static bool CameraAxes(double d[3][3])
{
	if (gTesting) {
		memcpy(d, gTestCam.d, sizeof gTestCam.d);
		return true;
	}
	if (gAxesHold && gAxesHeldSet) {
		memcpy(d, gAxesHeld, sizeof gAxesHeld);
		return true;
	}
	double pos[3], sc[3], m[9], f[9];
	if (!zbn::Camera(pos, sc, m))
		return false;
	RotFix(m, f);
	for (int c = 0; c < 3; ++c) {
		d[0][c] = f[c];
		d[1][c] = -f[3 + c];
		d[2][c] = f[6 + c];
	}
	if (gAxesHold) {
		memcpy(gAxesHeld, d, sizeof gAxesHeld);
		gAxesHeldSet = true;
	}
	return true;
}

// The snapped view's code ({} when turned to no view or unreadable), and
// whether the rotation changed since the last call. With sinceSettled, a
// rotation that has not moved since the view was last looked up counts as
// no view.
static std::vector<int> RotCodes(bool* changed = nullptr, bool sinceSettled = false)
{
	double pos[3], sc[3], m[9];
	if (changed)
		*changed = false;
	if (!zbn::Camera(pos, sc, m))
		return {};
	bool step = false;
	for (int i = 0; i < 9; ++i)
		step = step || (gRotHave && fabs(m[i] - gRotLast[i]) > 5e-4);
	memcpy(gRotLast, m, sizeof gRotLast);
	gRotHave = true;
	if (step)
		gRotMovedSinceSettled = true;
	if (changed)
		*changed = step;
	if (sinceSettled && !gRotMovedSinceSettled)
		return {};
	const int code = RotCode(m);
	return code < 0 ? std::vector<int>() : std::vector<int>{code};
}

// The snapped view's code now, without touching RotFollow's state.
static std::vector<int> CurrentRotCodes()
{
	double pos[3], sc[3], m[9];
	if (!gNativeOk || !zbn::Camera(pos, sc, m))
		return {};
	const int code = RotCode(m);
	return code < 0 ? std::vector<int>() : std::vector<int>{code};
}

static int ViewTickCodes(const std::vector<int>& codes);

// Marks the rotation as looked up: later lookups count only after it moves.
static void RotSettleHere()
{
	gRotMovedSinceSettled = false;
}

// Each worker pass: when the rotation has changed and then held still for
// 200 ms (a snap's animation has finished), the view is looked up.
static void RotFollow()
{
	if (!gNativeOk)
		return;
	EnterCriticalSection(&gOverlayLock);
	bool changed = false;
	const std::vector<int> codes = RotCodes(&changed, true);
	const DWORD now = GetTickCount();
	static std::vector<int> lastCodes;
	// After settling, an easing that creeps on (too slowly to count as
	// moving) can still land on a view: that is looked up too.
	const bool landed = gRotSettled && !Dragging() && !codes.empty() && codes != lastCodes;
	if (changed) {
		gRotChangedAt = now;
		gRotSettled = false;
		// Departure is remembered at once: a turn and snap can both finish
		// inside the settling time.
		gViewAway = true;
	} else if (landed || (!gRotSettled && now - gRotChangedAt >= 200)) {
		gRotSettled = true;
		lastCodes = codes;
		const int result = ViewTickCodes(codes);
		RotSettleHere();
		if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
			fprintf(f, "%lu rotation settled on code %d, result %d:", now, codes.empty() ? -1 : codes[0], result);
			for (int i = 0; i < 9; ++i)
				fprintf(f, " %.4f", gRotLast[i]);
			fprintf(f, "\n");
			fclose(f);
		}
	}
	LeaveCriticalSection(&gOverlayLock);
}

static bool AtView(const std::vector<int>& codes, int slot)
{
	return slot >= 0 && slot < 6 && std::find(codes.begin(), codes.end(), kViewCodes[slot]) != codes.end();
}

static void AddCodes(View& v, const std::vector<int>& codes)
{
	for (int c : codes)
		if (std::find(v.codes.begin(), v.codes.end(), c) == v.codes.end())
			v.codes.push_back(c);
}

// The view's rotation, from Live or the rotation read from memory. When the
// view is snapped to a slot's rotation after being away from it (or to
// another slot), that slot is shown and the model's silhouette matched.
// Snapped to a view without an image (while some view has one), the
// reference is cleared. Returns 10 + slot when it activated one, the slot if
// it was already showing, -2 when it cleared, or -1. Caller holds the lock.
static int ViewTickLocked(double rx, double ry, double rz)
{
	const int slot = MatchView(rx, ry, rz);
	int result = slot;
	if (slot < 0) {
		gViewAway = true;
		// Turning freely leaves the reference as it is.
		bool snapped = true;
		for (double a : {rx, ry, rz})
			if (AngleDiff(a, 90 * floor(a / 90 + 0.5)) > 0.5)
				snapped = false;
		if (snapped && AnyViewImage() && gActiveView != -2) {
			BlankView();
			result = -2;
		}
	} else {
		// A view loaded before its matrix codes were known learns them here.
		const std::vector<int> codes = CurrentRotCodes();
		const size_t before = gViews[slot].codes.size();
		AddCodes(gViews[slot], codes);
		if (gViews[slot].codes.size() != before)
			SaveViews();
		if (slot != gActiveView || gViewAway) {
			ActivateView(slot);
			result = 10 + slot;
		}
	}
	if ((result >= 10 || result == -2) && gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	return result;
}

// The same from the rotation matrices read from memory: codes are the
// snapped copies' RotCodes (none when turned freely). The view is the slot
// sharing the most codes with them. Caller holds the lock.
static int ViewTickCodes(const std::vector<int>& codes)
{
	LoadViews();
	if (codes.empty()) {
		gViewAway = true;  // turning freely leaves the reference as it is
		return -1;
	}
	int slot = -1;
	for (int i = 0; i < kDefaultView; ++i)
		if (gViews[i].used && AtView(codes, i))
			slot = i;
	int result = slot;
	if (slot < 0) {
		gViewAway = true;
		if (gActiveView != -2) {
			BlankView();
			result = -2;
		}
	} else if (slot != gActiveView || gViewAway) {
		ActivateView(slot);
		result = 10 + slot;
	}
	if ((result >= 10 || result == -2) && gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	return result;
}

// ---------------------------------------------------------------------------
// Native display. ZBrush draws its whole interface, the canvas included, into
// one image (the window image, ZbNative.h) and puts the parts that changed on
// screen with SetDIBitsToDevice. Jef takes that import's place: each rect
// ZBrush puts on screen is copied, the reference composited into the copy
// where ZBrush's canvas shows, and the copy put on screen instead. ZBrush's
// own image is never changed, so ZBrush draws exactly as it always does.
//
// On the canvas, a window pixel is ZBrush's canvas when it equals the shaded
// document pixel under it (I+280): anything else is a menu, popup, the view
// gizmo or the cursor drawn over it, and is left as it is in every mode. The
// canvas there is empty where the depth plane is (at or above D+1064).
// ---------------------------------------------------------------------------
typedef int (WINAPI* BlitFn)(HDC, int, int, DWORD, DWORD, int, int, UINT, UINT, const VOID*, const BITMAPINFO*, UINT);
static BlitFn gRealBlit = nullptr;
static int gBlitSlots = 0;
static volatile LONG gBlits = 0, gComposed = 0;
static RECT gCanvasRect = {0, 0, 0, 0};  // the canvas, ZBrush's client (window image) pixels
static OverlayState gShown;      // what gRefLayer was built for (ZBrush's UI thread only)
static bool gShownSet = false;
static volatile bool gRebuildWanted = false;  // a rebuild waited for the tracking lock
static Buffer32 gGizmoLayer;     // Adjust Image's handles (premultiplied)
static std::vector<uint32_t> gBlitOut;
// Held by the worker while it reads and writes the tracking data (depth,
// cloud, views), and by a PureRef rebuild, whose panel reads them.
static CRITICAL_SECTION gTrackLock;
// Per overlay pixel, as the blit hook last saw it (ZBrush's UI thread): 255
// the empty canvas, 0 the model, 128 something drawn over the canvas (or
// not seen yet). The worker copies it into gKeyShare (CopyKeyShare).
static SRWLOCK gKeyLock = SRWLOCK_INIT;
static std::vector<unsigned char> gKeyLive;
static int gKeyLiveW = 0, gKeyLiveH = 0;

// Has ZBrush put the canvas on screen again. ZBrush's window procedure answers
// WM_ERASEBKGND by blitting its window image (sub_1403FDBF0, ZWin_PaintBlit),
// so the rect is invalidated with an erase: the blit comes through the hook.
static void InvalidateCanvas()
{
	if (gZBrushWnd && gCanvasRect.right > gCanvasRect.left && gCanvasRect.bottom > gCanvasRect.top)
		InvalidateRect(gZBrushWnd, &gCanvasRect, TRUE);
}

// The canvas itself (the model or the empty canvas, nothing of ZBrush's drawn
// over it) at a screen point, as the blits last showed it.
static bool CanvasAt(POINT screen)
{
	const int x = static_cast<int>(floor(screen.x - gOverlay.screenX)), y = static_cast<int>(floor(screen.y - gOverlay.screenY));
	AcquireSRWLockShared(&gKeyLock);
	const bool on = x >= 0 && y >= 0 && x < gKeyLiveW && y < gKeyLiveH && gKeyLive[static_cast<size_t>(y) * gKeyLiveW + x] != 128;
	ReleaseSRWLockShared(&gKeyLock);
	return on;
}

// ZBrush's camera (position, scale, rotation matrix), each blit while the
// overlay shows (lock held; the test suite calls it directly). Turning
// (the rotation changing, or changed under 250 ms ago with a button down) and
// panning must not move or scale the reference: what the position changes by
// in a turn goes into the offset, and the image keeps its size through a turn
// (OverlayState::fix makes up what Persp changes ZBrush's scale by). Pans and
// zooms follow ZBrush's camera exactly, on the frame they happen.
static void FollowCamera(const double pos[3], const double sc[3], const double m[9], bool buttons, DWORD now)
{
	static double last[9];
	static bool have = false;
	static DWORD turnedAt = 0;
	bool step = false;
	for (int k = 0; k < 9; ++k)
		step = step || (have && fabs(m[k] - last[k]) > 5e-4);
	memcpy(last, m, sizeof last);
	have = true;
	if (step)
		turnedAt = now;
	const bool rotating = step || (buttons && turnedAt && now - turnedAt < 250);
	gTurning = rotating;
	if (gAnchorScale <= 0)
		return;
	OverlayState& st = gOverlay;
	const double r = sc[0] / gAnchorScale, px = pos[0], py = pos[1];
	if (!(r > 0 && r < 1e5 && fabs(px) < 1e6 && fabs(py) < 1e6))
		return;
	if (rotating && st.ratio > 0) {
		st.fix = std::max(0.01, std::min(100.0, st.fix * st.ratio / r));
		st.offX += (px - st.px) / (r * st.fix);
		st.offY += (py - st.py) / (r * st.fix);
	}
	st.ratio = r;
	st.px = px;
	st.py = py;
}

static void NativeFollow()
{
	double pos[3], sc[3], m[9];
	if (gTesting)
		return;
	gCamOk = zbn::Camera(pos, sc, m);
	if (gCamOk)
		FollowCamera(pos, sc, m, Dragging(), GetTickCount());
}

// What one blit needs from ZBrush, read once for it.
struct NativeFrame {
	zbn::ViewMap vm;
	zbn::Img shaded, depth;      // the composite: the frame being drawn
	float empty = 0;
	bool layer = false;          // the finished frame's planes, read and the composite's size
	zbn::Img lshaded, ldepth;
	float lempty = 0;
	int ox = 0, oy = 0;          // the document's (0, 0), window pixels
	int ow = 0, oh = 0;          // the overlay (the document at the zoom)
	int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;  // the canvas showing it, window pixels
	int tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;  // ZBrush's Thumbnail View, if shown (else empty)
	zbn::Img thumb;                          // its image, and the part of it shown there
	float thumbSrc[4] = {0, 0, 0, 0};
};

static bool NativeFrameNow(NativeFrame& f)
{
	if (!zbn::View(f.vm) || !zbn::Shaded(f.shaded) || !zbn::Depth(f.depth))
		return false;
	if (f.shaded.w != f.depth.w || f.shaded.h != f.depth.h || fabs(f.shaded.w - f.vm.docW) > 0.5 || fabs(f.shaded.h - f.vm.docH) > 0.5)
		return false;
	f.empty = zbn::EmptyIn(f.depth);
	f.layer = zbn::LayerPlane(280, f.lshaded) && zbn::LayerPlane(272, f.ldepth) && f.lshaded.w == f.shaded.w && f.lshaded.h == f.shaded.h &&
		f.ldepth.w == f.shaded.w && f.ldepth.h == f.shaded.h && f.lshaded.bpp == 32 && f.ldepth.bpp == 32 &&
		f.lshaded.px != f.shaded.px;
	if (f.layer)
		f.lempty = zbn::EmptyIn(f.ldepth);
	f.ox =static_cast<int>(floor(f.vm.ox + 0.5));
	f.oy = static_cast<int>(floor(f.vm.oy + 0.5));
	f.ow = static_cast<int>(f.vm.docW * f.vm.zoom + 0.5);
	f.oh = static_cast<int>(f.vm.docH * f.vm.zoom + 0.5);
	f.cx0 = std::max(f.vm.vx0, f.ox);
	f.cy0 = std::max(f.vm.vy0, f.oy);
	f.cx1 = std::min(f.vm.vx1, f.ox + f.ow);
	f.cy1 = std::min(f.vm.vy1, f.oy + f.oh);
	if (!zbn::Thumbnail(f.vm, f.tx0, f.ty0, f.tx1, f.ty1) || !zbn::ThumbnailImage(f.thumb, f.thumbSrc))
		f.tx0 = f.ty0 = f.tx1 = f.ty1 = 0;
	return f.cx1 > f.cx0 && f.cy1 > f.cy0 && f.ow > 0 && f.oh > 0;
}

static bool SameLayout(const OverlayState& a, const OverlayState& b)
{
	return a.ratio == b.ratio && a.px == b.px && a.py == b.py && a.ax == b.ax && a.ay == b.ay && a.offX == b.offX && a.offY == b.offY &&
		a.imgSX == b.imgSX && a.imgSY == b.imgSY && a.imgX == b.imgX && a.imgY == b.imgY && a.imgRot == b.imgRot && a.fix == b.fix &&
		a.alpha == b.alpha && a.pixelsPerDoc == b.pixelsPerDoc && a.docW == b.docW && a.docH == b.docH;
}

// Brings the layout up to date for a blit (ZBrush's UI thread): the frame's
// placement, the camera, and the reference layer when any of it changed.
// False when there is nothing to show.
static bool NativeLayout(const NativeFrame& f, OverlayState& st)
{
	POINT org = {f.ox, f.oy};
	if (gZBrushWnd)
		ClientToScreen(gZBrushWnd, &org);
	EnterCriticalSection(&gOverlayLock);
	OverlayState& o = gOverlay;
	o.screenX = org.x;
	o.screenY = org.y;
	o.pixelsPerDoc = f.vm.zoom;
	o.docW = f.vm.docW;
	o.docH = f.vm.docH;
	gViewX0 = f.cx0 - f.ox;
	gViewY0 = f.cy0 - f.oy;
	gViewX1 = f.cx1 - f.ox;
	gViewY1 = f.cy1 - f.oy;
	gCanvasRect = {f.cx0, f.cy0, f.cx1, f.cy1};
	NativeFollow();
	st = o;
	const bool redraw = gRedrawPending;
	gRedrawPending = false;
	LeaveCriticalSection(&gOverlayLock);
	if (!st.visible)
		return false;
	if (!redraw && !gRebuildWanted && gShownSet && SameLayout(st, gShown) && gRefLayer.w == f.ow && gRefLayer.h == f.oh)
		return true;
	// PureRef's panel reads the tracking data: built when the worker is not
	// in the middle of changing it, else the worker asks again once it is out.
	const bool needsTrack = gMode == 1;
	if (needsTrack && !TryEnterCriticalSection(&gTrackLock)) {
		gRebuildWanted = true;
		return gShownSet && gRefLayer.w == f.ow && gRefLayer.h == f.oh;
	}
	gRebuildWanted = false;
	const bool built = BuildRefLayer(st);
	if (needsTrack)
		LeaveCriticalSection(&gTrackLock);
	if (!built)
		return false;
	gGizmoLayer.Free();
	if (gAdjust && gMode == 0 && gGizmoLayer.Resize(f.ow, f.oh)) {
		memset(gGizmoLayer.bits, 0, static_cast<size_t>(f.ow) * f.oh * 4);
		std::vector<DrawOp> on;
		DrawGizmo(st, f.ow, f.oh, on);
		RunOps(gGizmoLayer, on);
	}
	gShown = st;
	gShownSet = true;
	// The rest of the canvas shows the old layout until ZBrush puts it on
	// screen again.
	InvalidateCanvas();
	return true;
}

// Window pixel w at (x, y), inside the Thumbnail View's rectangle, is the
// thumbnail's own image (ZBrush copies it there, scaled to the rectangle):
// within a few levels of the image pixel it maps to or a neighbour of it.
static bool IsThumbnail(const NativeFrame& f, int x, int y, uint32_t w)
{
	const double sx = f.thumbSrc[0] + (x - f.tx0 + 0.5) * (f.thumbSrc[2] - f.thumbSrc[0]) / (f.tx1 - f.tx0);
	const double sy = f.thumbSrc[1] + (y - f.ty0 + 0.5) * (f.thumbSrc[3] - f.thumbSrc[1]) / (f.ty1 - f.ty0);
	const int cx = static_cast<int>(floor(sx)), cy = static_cast<int>(floor(sy));
	for (int ny = cy - 1; ny <= cy + 1; ++ny) {
		if (ny < 0 || ny >= f.thumb.h)
			continue;
		const uint32_t* row = f.thumb.Row32(ny);
		for (int nx = cx - 1; nx <= cx + 1; ++nx) {
			if (nx < 0 || nx >= f.thumb.w)
				continue;
			int most = 0;
			for (int k = 0; k < 24; k += 8)
				most = std::max(most, abs(static_cast<int>(w >> k & 255) - static_cast<int>(row[nx] >> k & 255)));
			if (most <= 12)
				return true;
		}
	}
	return false;
}

// The camera moved (zoom, pan or turn) within the last kSettleMs. ZBrush
// redraws the canvas part by part as the camera moves, so the window image
// and the shaded plane it is compared with can be a frame apart: model
// pixels near the silhouette then fail the match and would show through
// the PureRef panel as if ZBrush had drawn them over the canvas. Called by
// the painting thread and the worker.
static bool CameraMoving()
{
	static const ULONGLONG kSettleMs = 500;
	static SRWLOCK lock = SRWLOCK_INIT;
	static double last[15] = {};
	static ULONGLONG moved = 0;
	double pos[3], sc[3], rot[9];
	if (!zbn::Camera(pos, sc, rot))
		return false;
	double now[15];
	memcpy(now, pos, sizeof pos);
	memcpy(now + 3, sc, sizeof sc);
	memcpy(now + 6, rot, sizeof rot);
	const ULONGLONG t = GetTickCount64();
	AcquireSRWLockExclusive(&lock);
	if (memcmp(now, last, sizeof now)) {
		memcpy(last, now, sizeof now);
		moved = t;
	}
	const bool moving = t - moved < kSettleMs;
	ReleaseSRWLockExclusive(&lock);
	return moving;
}

// The cursor over the PureRef panel (the panel then fades to 40%), for an
// overlay of ow x oh window pixels. Not while the camera moves: a zoom or
// pan that passes the cursor over the panel leaves it solid, and it fades
// once the camera has settled with the cursor still over it.
static bool PanelHover(int ow, int oh, const OverlayState& st)
{
	if (gMode != 1 || ow <= 0 || oh <= 0)
		return false;
	int px = 0, py = 0, pw = 0, ph = 0;
	PanelRect(ow, oh, px, py, pw, ph);
	POINT cur;
	GetCursorPos(&cur);
	const double cxo = cur.x - st.screenX, cyo = cur.y - st.screenY;
	return cxo >= px && cxo < px + pw && cyo >= py && cyo < py + ph && !CameraMoving();
}

static void ProjectLog(const char* what, const std::wstring& path);

// ZBrush's canvas widgets at the canvas's top-right corner (the navigation
// head and the axis gizmo) lie inside this square of window pixels.
static const int kWidgetBox = 300;

static void WidgetBox(const NativeFrame& f, int& x0, int& y0, int& x1, int& y1)
{
	x1 = f.cx1;
	y0 = f.cy0;
	x0 = std::max(f.cx0, x1 - kWidgetBox);
	y1 = std::min(f.cy1, y0 + kWidgetBox);
}

// The widgets alone in their box, by the key the last composites recorded: no
// long run of what ZBrush draws over the canvas (128) along the box's left
// or bottom edge. The widgets sit against the canvas's top and right edges
// (as does ZBrush's thin frame line, which only crosses the left and bottom
// edges as a pixel or two). A menu or popup open over the box is far wider
// and taller than they are, so it crosses the left or bottom edge, and then
// stays on top. Takes gKeyLock held.
static bool WidgetsAlone(const NativeFrame& f)
{
	int x0, y0, x1, y1;
	WidgetBox(f, x0, y0, x1, y1);
	if (x1 - x0 < 32 || y1 - y0 < 32 || gKeyLiveW != f.ow || gKeyLiveH != f.oh)
		return false;
	auto ui = [&](int x, int y) { return gKeyLive[static_cast<size_t>(y - f.oy) * f.ow + (x - f.ox)] == 128; };
	const int kRun = 16;
	int run = 0;
	for (int x = x0; x < x1; ++x)
		if ((run = ui(x, y1 - 1) ? run + 1 : 0) >= kRun)
			return false;
	run = 0;
	for (int y = y0; y < y1; ++y)
		if ((run = ui(x0, y) ? run + 1 : 0) >= kRun)
			return false;
	return true;
}

static inline uint32_t Over(uint32_t top, uint32_t under)
{
	const unsigned a = top >> 24;
	if (a == 255)
		return top | 0xFF000000u;
	if (!a)
		return under;
	const unsigned k = 255 - a;
	uint32_t o = 0xFF000000u;
	for (int s = 0; s < 24; s += 8) {
		const unsigned v = (top >> s & 255) + ((under >> s & 255) * k + 127) / 255;
		o |= (v > 255 ? 255 : v) << s;
	}
	return o;
}

// Composites rows of the window image (src, window pixels from wx0, wy0) into
// dst, and records what each canvas pixel is in gKeyLive.
static void ComposeRows(const unsigned char* src, int srcStride, int wx0, int wy0, int cols, int rows, uint32_t* dst,
	const NativeFrame& f, const OverlayState& st)
{
	const int x0 = std::max(wx0, f.cx0), x1 = std::min(wx0 + cols, f.cx1);
	const int y0 = std::max(wy0, f.cy0), y1 = std::min(wy0 + rows, f.cy1);
	const bool exact = fabs(f.vm.zoom - 1) < 1e-6;
	const bool loose = f.vm.zoom < 1;  // averaged down: within a few levels
	const double inv = 1 / f.vm.zoom;
	const uint32_t* ref = reinterpret_cast<const uint32_t*>(gRefLayer.bits);
	const uint32_t* giz = gGizmoLayer.bits && gGizmoLayer.w == f.ow && gGizmoLayer.h == f.oh ? reinterpret_cast<const uint32_t*>(gGizmoLayer.bits) : nullptr;
	const int m = (100 - gModelOpacity) * 256 / 100;
	int px = 0, py = 0, pw = 0, ph = 0;
	PanelRect(f.ow, f.oh, px, py, pw, ph);
	const bool hover = PanelHover(f.ow, f.oh, st);
	AcquireSRWLockExclusive(&gKeyLock);
	if (gKeyLiveW != f.ow || gKeyLiveH != f.oh) {
		gKeyLive.assign(static_cast<size_t>(f.ow) * f.oh, 128);
		gKeyLiveW = f.ow;
		gKeyLiveH = f.oh;
	}
	// The panel covers ZBrush's canvas widgets too while the cursor is off it.
	int bx0, by0, bx1, by1;
	WidgetBox(f, bx0, by0, bx1, by1);
	const bool coverWidgets = gMode == 1 && !hover && WidgetsAlone(f);
	// While the camera moves, the panel covers everything in its rectangle
	// (a menu can't be opened mid-drag): the mismatches then are the model.
	const bool camMoving = CameraMoving();
	const bool moving = gMode == 1 && !hover && camMoving;
	// Where each canvas pixel on screen came from (logged while the camera
	// moves): the finished frame, the frame being drawn, or neither.
	volatile LONG fromLayer = 0, fromComposite = 0, fromNeither = 0;
	// Is window pixel w the shaded plane p's pixel at (dx, dy) (exactly, or
	// scaled: ZBrush's own resampling may round a pixel to its neighbour, or
	// average a few, so near any of the shaded pixels round it). What ZBrush
	// draws over the canvas is far from all of them.
	auto shows = [&](const zbn::Img& p, int dx, int dy, uint32_t w) {
		if (((w ^ p.Row32(dy)[dx]) & 0xFFFFFFu) == 0)
			return true;
		for (int ny = -1; !exact && ny <= 1; ++ny) {
			const int sy = dy + ny;
			if (sy < 0 || sy >= p.h)
				continue;
			const uint32_t* shr = p.Row32(sy);
			for (int nx = -1; nx <= 1; ++nx) {
				const int sx = dx + nx;
				if (sx < 0 || sx >= p.w)
					continue;
				const uint32_t cn = shr[sx];
				int most = 0;
				for (int k = 0; k < 24; k += 8)
					most = std::max(most, abs(static_cast<int>(w >> k & 255) - static_cast<int>(cn >> k & 255)));
				if (most <= (loose ? 40 : 12))
					return true;
			}
		}
		return false;
	};
	std::vector<int> dxOf(std::max(0, x1 - x0));
	for (int x = x0; x < x1; ++x)
		dxOf[x - x0] = std::min(f.shaded.w - 1, std::max(0, static_cast<int>(floor((x + 0.5 - f.vm.ox) * inv))));
	ParallelRows(0, rows, [&](int ja, int jb) {
	for (int j = ja; j < jb; ++j) {
		const uint32_t* s = reinterpret_cast<const uint32_t*>(src + static_cast<size_t>(j) * srcStride);
		uint32_t* d = dst + static_cast<size_t>(j) * cols;
		memcpy(d, s, static_cast<size_t>(cols) * 4);
		const int y = wy0 + j;
		if (y < y0 || y >= y1)
			continue;
		const int dy = std::min(f.shaded.h - 1, std::max(0, static_cast<int>(floor((y + 0.5 - f.vm.oy) * inv))));
		const float* z = f.depth.Row(dy);
		const float* lz = f.layer ? f.ldepth.Row(dy) : nullptr;
		const int yo = y - f.oy;
		const uint32_t* refRow = ref + static_cast<size_t>(yo) * f.ow;
		unsigned char* key = &gKeyLive[static_cast<size_t>(yo) * f.ow];
		const bool panelRow = gMode == 1 && yo >= py && yo < py + ph;
		LONG nLayer = 0, nComposite = 0, nNeither = 0;
		for (int x = x0; x < x1; ++x) {
			const int dx = dxOf[x - x0];
			const uint32_t w = s[x - wx0];
			// ZBrush draws a frame into its composite part by part, and puts
			// the finished frame into the layer's planes: while the camera
			// moves, the screen can show the last finished frame while the
			// composite is half drawn (its colour and depth even a part
			// apart). So each pixel is keyed from the frame it actually came
			// from: the finished frame's colour and depth first, else the
			// composite's; neither, ZBrush drew it over the canvas. When
			// ZBrush is idle the two are the same frame. Builds 280 and 281
			// guessed from the pixel's colour instead, and still flickered.
			int kindOf = 128;
			if (f.layer && shows(f.lshaded, dx, dy, w)) {
				kindOf = lz[dx] >= f.lempty ? 255 : 0;
				++nLayer;
			} else if (shows(f.shaded, dx, dy, w)) {
				kindOf = z[dx] >= f.empty ? 255 : 0;
				++nComposite;
			} else {
				++nNeither;
			}
			const int xo = x - f.ox;
			const unsigned char kind = static_cast<unsigned char>(kindOf);
			key[xo] = kind;
			// What ZBrush draws over the canvas stays on top of the panel
			// (submenus, the cursor), except its Thumbnail View, which the
			// panel covers: in its rectangle, the pixels that are the
			// thumbnail's own image (a menu open over it stays on top). And
			// the head and axis gizmo, while the cursor is off the panel and
			// no menu is open over them.
			const bool inPanel = gMode == 1 && panelRow && xo >= px && xo < px + pw;
			if (kind == 128 && !(inPanel && (moving || (coverWidgets && x >= bx0 && x < bx1 && y >= by0 && y < by1) ||
				(x >= f.tx0 && x < f.tx1 && y >= f.ty0 && y < f.ty1 && IsThumbnail(f, x, y, w)))))
				continue;
			uint32_t& out = d[x - wx0];
			const uint32_t rf = refRow[xo];
			if (gMode == 1) {
				if (inPanel) {
					if (!hover) {
						out = rf | 0xFF000000u;
					} else {
						const unsigned a = 102;
						const uint32_t p = a << 24 | ((rf >> 16 & 255) * a / 255) << 16 | ((rf >> 8 & 255) * a / 255) << 8 | (rf & 255) * a / 255;
						out = Over(p, w);
					}
				} else if (kind == 255) {
					out = Over(rf, w);
				}
			} else if (kind == 255) {
				out = Over(rf, w);
			} else if (m > 0 && (rf >> 24)) {
				// Model Opacity: the reference through the model, as Image Plane
				// shows it. ref is premultiplied: rf - c * a is a * (reference - model).
				const int a = static_cast<int>(rf >> 24);
				uint32_t o = 0xFF000000u;
				for (int k = 0; k < 24; k += 8) {
					const int cv = static_cast<int>(w >> k & 255), rv = static_cast<int>(rf >> k & 255);
					const int v = cv + (rv - cv * a / 255) * m / 256;
					o |= static_cast<uint32_t>(v < 0 ? 0 : v > 255 ? 255 : v) << k;
				}
				out = o;
			}
			if (giz)
				out = Over(giz[static_cast<size_t>(yo) * f.ow + xo], out);
		}
		InterlockedAdd(&fromLayer, nLayer);
		InterlockedAdd(&fromComposite, nComposite);
		InterlockedAdd(&fromNeither, nNeither);
	}
	});
	// While the camera moves, once a second: where the canvas pixels on screen
	// came from, and whether the frames differed (the case keyed per frame).
	static ULONGLONG loggedAt = 0;
	static LONG sumLayer = 0, sumComposite = 0, sumNeither = 0;
	if (camMoving) {
		sumLayer += fromLayer;
		sumComposite += fromComposite;
		sumNeither += fromNeither;
		const ULONGLONG t = GetTickCount64();
		if (t - loggedAt >= 1000) {
			loggedAt = t;
			char line[200];
			sprintf_s(line, "moving: canvas pixels from the finished frame %ld, the frame being drawn %ld, neither %ld (layer planes %s)",
				sumLayer, sumComposite, sumNeither, f.layer ? "read" : "not read");
			ProjectLog(line, L"");
			sumLayer = sumComposite = sumNeither = 0;
		}
	}
	// Thin things ZBrush draws over the canvas (its document frame lines, a
	// pixel or two wide) go behind the panel too, while the cursor is off it.
	// A menu is a solid block of them, long both ways, and stays on top. Done
	// once this blit's key is complete, as the test reads its neighbours.
	if (gMode == 1 && !hover) {
		const int kThin = 12;
		auto ui = [&](int xo, int yo) { return gKeyLive[static_cast<size_t>(yo) * f.ow + xo] == 128; };
		auto thin = [&](int xo, int yo) {
			int h = 1, v = 1;
			for (int k = 1; h < kThin && xo - k >= 0 && ui(xo - k, yo); ++k) ++h;
			for (int k = 1; h < kThin && xo + k < f.ow && ui(xo + k, yo); ++k) ++h;
			if (h < kThin)
				return true;
			for (int k = 1; v < kThin && yo - k >= 0 && ui(xo, yo - k); ++k) ++v;
			for (int k = 1; v < kThin && yo + k < f.oh && ui(xo, yo + k); ++k) ++v;
			return v < kThin;
		};
		const int pya = std::max(y0, f.oy + py), pyb = std::min(y1, f.oy + py + ph);
		const int pxa = std::max(x0, f.ox + px), pxb = std::min(x1, f.ox + px + pw);
		for (int y = pya; y < pyb; ++y) {
			const int yo = y - f.oy;
			uint32_t* d = dst + static_cast<size_t>(y - wy0) * cols;
			const uint32_t* refRow = ref + static_cast<size_t>(yo) * f.ow;
			for (int x = pxa; x < pxb; ++x) {
				const int xo = x - f.ox;
				if (ui(xo, yo) && thin(xo, yo))
					d[x - wx0] = refRow[xo] | 0xFF000000u;
			}
		}
	}
	// A menu that opened (or closed) over the widgets in this blit: the
	// canvas is put on screen again with the right choice.
	const bool after = gMode == 1 && !hover && WidgetsAlone(f);
	ReleaseSRWLockExclusive(&gKeyLock);
	if (after != coverWidgets)
		InvalidateCanvas();
	static int logged = -1;
	if (gMode == 1 && static_cast<int>(after) != logged) {
		logged = after;
		ProjectLog(after ? "panel covers the canvas widgets" : "canvas widgets on top (cursor over the panel, or a menu open over them)", L"");
	}
}

static bool NativeCompose(HDC dc, int xd, int yd, DWORD w, DWORD h, int xs, int ys, UINT start, UINT lines, const VOID* bits,
	const BITMAPINFO* bmi, UINT use, int& result)
{
	if (!bmi)
		return false;
	const BITMAPINFOHEADER& bh = bmi->bmiHeader;
	if (!bits || bh.biBitCount != 32 || bh.biCompression != BI_RGB || bh.biHeight >= 0 || xs || ys || start || use != DIB_RGB_COLORS || !w || !lines)
		return false;
	// g_WindowImage is the window being painted (ZWin_PaintBlit reads it the
	// same way): only the main window's is composited, not a popup's or a
	// floating palette's (its image is the main window's client, rounded up).
	zbn::Img win;
	RECT client;
	if (!zbn::Window(win) || win.stride != bh.biWidth * 4 || !gZBrushWnd || !GetClientRect(gZBrushWnd, &client) ||
		win.w < client.right || win.w > client.right + 32 || win.h < client.bottom || win.h > client.bottom + 32)
		return false;
	const uintptr_t at = reinterpret_cast<uintptr_t>(bits), base = reinterpret_cast<uintptr_t>(win.px);
	if (at < base || at - base >= static_cast<size_t>(win.stride) * win.h || (at - base) % 4)
		return false;
	const int wy0 = static_cast<int>((at - base) / win.stride), wx0 = static_cast<int>((at - base) % win.stride / 4);
	const int cols = std::min(static_cast<int>(w), win.w - wx0);
	const int rows = std::min(std::min(static_cast<int>(lines), static_cast<int>(h)), std::min(static_cast<int>(-bh.biHeight), win.h - wy0));
	if (cols <= 0 || rows <= 0)
		return false;
	NativeFrame f;
	if (!NativeFrameNow(f) || wx0 >= f.cx1 || wx0 + cols <= f.cx0 || wy0 >= f.cy1 || wy0 + rows <= f.cy0)
		return false;
	OverlayState st;
	if (!NativeLayout(f, st))
		return false;
	gBlitOut.resize(static_cast<size_t>(cols) * rows);
	ComposeRows(static_cast<const unsigned char*>(bits), win.stride, wx0, wy0, cols, rows, gBlitOut.data(), f, st);
	BITMAPINFO bi = *bmi;
	bi.bmiHeader.biWidth = cols;
	bi.bmiHeader.biHeight = -rows;
	bi.bmiHeader.biSizeImage = 0;
	result = gRealBlit(dc, xd, yd, cols, rows, 0, 0, 0, rows, gBlitOut.data(), &bi, use);
	InterlockedIncrement(&gComposed);
	gLastFrameAt = GetTickCount();
	return true;
}

// A fault reading ZBrush's objects (a layout this build does not know) turns
// the overlay off instead of taking ZBrush down.
static bool SafeCompose(HDC dc, int xd, int yd, DWORD w, DWORD h, int xs, int ys, UINT start, UINT lines, const VOID* bits,
	const BITMAPINFO* bmi, UINT use, int& result)
{
	__try {
		return NativeCompose(dc, xd, yd, w, h, xs, ys, start, lines, bits, bmi, use, result);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		gNativeOk = false;
		return false;
	}
}

static int WINAPI NativeBlit(HDC dc, int xd, int yd, DWORD w, DWORD h, int xs, int ys, UINT start, UINT lines, const VOID* bits,
	const BITMAPINFO* bmi, UINT use)
{
	InterlockedIncrement(&gBlits);
	int result = 0;
	if (gNativeOk && gOverlay.visible && SafeCompose(dc, xd, yd, w, h, xs, ys, start, lines, bits, bmi, use, result))
		return result;
	if (!gNativeOk && gOverlay.visible) {
		gOverlay.visible = false;
		if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
			fprintf(f, "%lu overlay off: a fault reading ZBrush's display\n", GetTickCount());
			fclose(f);
		}
	}
	return gRealBlit(dc, xd, yd, w, h, xs, ys, start, lines, bits, bmi, use);
}

// The worker's copy of what the blits saw (gKeyShare: 255 background, 0 the
// model, 128 neither), and how much of each.
static void CopyKeyShare()
{
	AcquireSRWLockShared(&gKeyLock);
	gKeyShare = gKeyLive;
	gKeyW = gKeyLiveW;
	gKeyH = gKeyLiveH;
	ReleaseSRWLockShared(&gKeyLock);
	size_t bg = 0, model = 0;
	for (unsigned char k : gKeyShare) {
		bg += k == 255;
		model += k == 0;
	}
	gMagentaShare = gKeyShare.empty() ? 0 : 100.0 * bg / gKeyShare.size();
	gModelPixels = static_cast<double>(model);
}

// gDepth from ZBrush's depth plane (I+272): 32-bit floats, one per document
// pixel; empty pixels hold the empty value (35840 in ZBrush 2023).
static void NativeDepth()
{
	zbn::Img z;
	if (!zbn::Depth(z)) {
		gDepth.ok = false;
		return;
	}
	// The plane's own empty value (24000 or 35840), as the depth readers expect.
	const float empty = zbn::EmptyIn(z) + 1;
	gDepth.ok = true;
	gDepth.base = reinterpret_cast<uintptr_t>(z.px);
	gDepth.image = z.obj;
	gDepth.scale = 1;
	gDepth.pitch = z.stride;
	gDepth.stride = 4;
	gDepth.type = 0;
	gDepth.w = z.w;
	gDepth.h = z.h;
	gDepth.bg = empty;
}

static LRESULT CALLBACK WorkerProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_RS_AUTOFIT:
		// The key as the latest blit left it (the script may have just
		// framed the model), not as the worker last copied it.
		CopyKeyShare();
		try { return AutoFitOnOverlay(); } catch (...) { return -8; }
	case WM_RS_REDRAW:
		EnterCriticalSection(&gOverlayLock);
		gRedrawPending = true;
		LeaveCriticalSection(&gOverlayLock);
		InvalidateCanvas();
		return 0;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

// The worker: what is too slow for ZBrush's UI thread (looking views up,
// matching silhouettes, the depth cloud, Auto Fit), every 30 ms. Messages
// come to a message-only window.
static DWORD WINAPI WorkerThread(LPVOID ready)
{
	StartGdiplus();
	WNDCLASSW wc = {};
	wc.lpfnWndProc = WorkerProc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"JRefWorker";
	RegisterClassW(&wc);
	gOverlayWnd = CreateWindowExW(0, wc.lpszClassName, L"Jef", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
	SetEvent(static_cast<HANDLE>(ready));
	DWORD fpsAt = GetTickCount();
	LONG fpsFrom = gComposed;
	MSG msg;
	for (;;) {
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT)
				return 0;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (gAdjustUndoKey) {
			EnterCriticalSection(&gOverlayLock);
			const LONG key = InterlockedExchange(&gAdjustUndoKey, 0);
			if (gAdjust && AdjustUndo(key == 2))
				gRedrawPending = true;
			LeaveCriticalSection(&gOverlayLock);
			InvalidateCanvas();
		}
		if (gAdjustEscape) {
			EnterCriticalSection(&gOverlayLock);
			gAdjustEscape = false;
			if (gAdjust) {
				SaveAdjustToView();
				gAdjust = false;
				gAdjustDrag = 0;
				gRedrawPending = true;
			}
			LeaveCriticalSection(&gOverlayLock);
			InvalidateCanvas();
		}
		EnterCriticalSection(&gOverlayLock);
		const OverlayState st = gOverlay;
		LeaveCriticalSection(&gOverlayLock);
		if (st.visible) {
			// ZBrush repaints only patches round the cursor as it moves: when
			// the cursor goes onto or off the panel, the whole canvas is
			// repainted, so the panel fades or comes back all at once (not
			// patch by patch, half faded).
			static int hoverDrawn = -1;
			const int hover = PanelHover(gRefLayer.w, gRefLayer.h, st) ? 1 : 0;
			if (hover != hoverDrawn) {
				hoverDrawn = hover;
				InvalidateCanvas();
			}
			// The camera settled: the whole canvas is put on screen once more,
			// composited from ZBrush's finished frame (PureRef's panel stops
			// covering everything in its rectangle).
			static bool movingDrawn = false;
			const bool moving = CameraMoving();
			if (movingDrawn && !moving)
				InvalidateCanvas();
			movingDrawn = moving;
			CopyKeyShare();
			EnterCriticalSection(&gTrackLock);
			RotFollow();
			NativeDepth();
			ViewJobStep(st);
			ViewRefreshStep(st);
			DepthMapStep(st);
			LeaveCriticalSection(&gTrackLock);
			// A layout these changed (a view snapped to, a frame for the
			// cells) shows once ZBrush puts the canvas on screen again: asked
			// for here, as ZBrush may be idle.
			EnterCriticalSection(&gOverlayLock);
			const bool pending = gRedrawPending;
			LeaveCriticalSection(&gOverlayLock);
			if (pending || gRebuildWanted)
				InvalidateCanvas();
		}
		const DWORD now = GetTickCount();
		if (now - fpsAt >= 1000) {
			const LONG n = gComposed;
			gFps = (n - fpsFrom) * 1000.0 / (now - fpsAt);
			fpsFrom = n;
			fpsAt = now;
		}
		MsgWaitForMultipleObjects(0, nullptr, FALSE, 30, QS_ALLINPUT);
	}
}

static void EnsureLock()
{
	if (!gOverlayLockReady) {
		InitializeCriticalSection(&gOverlayLock);
		InitializeCriticalSection(&gTrackLock);
		gOverlayLockReady = true;
	}
}

// Once a session: finds ZBrush's internals, replaces its blit, starts the
// worker and the input hooks, and keeps the DLL loaded for them. False (and
// the reason logged) when this ZBrush is not one Jef knows.
static bool EnsureOverlay()
{
	EnsureLock();
	if (gOverlayWnd)
		return gNativeOk;
	static bool tried = false;
	if (tried)
		return false;
	tried = true;
	HMODULE self = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&EnsureOverlay), &self);
	const DWORD t0 = GetTickCount();
	const bool found = zbn::Resolve();
	gRealBlit = reinterpret_cast<BlitFn>(GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "SetDIBitsToDevice"));
	if (found && gRealBlit)
		gBlitSlots = zbn::HookImport(reinterpret_cast<void*>(gRealBlit), reinterpret_cast<void*>(&NativeBlit));
	EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&gZBrushWnd));
	gNativeOk = found && gBlitSlots > 0 && gZBrushWnd;
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		const zbn::State& s = zbn::S();
		fprintf(f, "%lu native: %s; ZBrush %s, code %p-%p (%lu functions), document global %p, window image global %p, projection %p, thumbnail globals %p %p, "
			"menu bar %p layout %p, offsets view %#x camera %#x %#x rotation %#x, blit slots replaced %d, ZBrush window %p, %lu ms;%s\n",
			GetTickCount(), gNativeOk ? "ready" : found ? "found, but the blit or window is missing" : s.why.c_str(), s.version.c_str(),
			reinterpret_cast<void*>(s.codeLo), reinterpret_cast<void*>(s.codeHi), s.fnCount,
			reinterpret_cast<void*>(s.docGlobal), reinterpret_cast<void*>(s.winGlobal), reinterpret_cast<void*>(s.projGlobal),
			reinterpret_cast<void*>(s.uiGlobal), reinterpret_cast<void*>(s.thumbOffGlobal), reinterpret_cast<void*>(s.menuBarGlobal),
			reinterpret_cast<void*>(s.layoutFn), s.oDocView, s.oCamPos, s.oCamScale, s.CamRot(), gBlitSlots, reinterpret_cast<void*>(gZBrushWnd), GetTickCount() - t0,
			s.notes.empty() ? " everything found" : s.notes.c_str());
		fclose(f);
	}
	if (!gNativeOk)
		return false;
	HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	HANDLE thread = CreateThread(nullptr, 0, WorkerThread, ready, 0, &gOverlayThreadId);
	if (thread) {
		WaitForSingleObject(ready, 5000);
		CloseHandle(thread);
	}
	CloseHandle(ready);
	CloseHandle(CreateThread(nullptr, 0, HookThread, nullptr, 0, nullptr));
	return gOverlayWnd != nullptr;
}

// text: "docW docH ratio px py anchorX anchorY [scale]": the document's size,
// ZBrush's layout as TransformGet gives it (ratio: its scale over the
// anchor's), and the scale itself. Shows the reference. Returns 100, -1 for
// bad arguments, -2 if this ZBrush's display is not one Jef can read (see
// nav_log.txt).
ZFUNC RSOverlayStart(char* text, double, char*, int, char*, int, char**)
{
	double dw, dh, r, px, py, ax, ay, sx = 0;
	if (!text || sscanf(text, "%lf %lf %lf %lf %lf %lf %lf %lf", &dw, &dh, &r, &px, &py, &ax, &ay, &sx) < 7 || dw < 1 || dh < 1 || r <= 0)
		return -1;
	if (!EnsureOverlay())
		return -2;
	EnterCriticalSection(&gOverlayLock);
	gOverlay.docW = dw;
	gOverlay.docH = dh;
	gOverlay.alpha = 255;
	gOverlay.ratio = r;
	gOverlay.px = px;
	gOverlay.py = py;
	gOverlay.ax = ax;
	gOverlay.ay = ay;
	if (sx > 0)
		gAnchorScale = sx / r;
	gOverlay.visible = true;
	gShownSet = false;
	gRedrawPending = true;
	// Only a view's image is shown, once its view is snapped to.
	LoadViews();
	LoadDisplay();
	BlankView();
	LeaveCriticalSection(&gOverlayLock);
	// The canvas, for the first repaint (the blits set it from then on).
	NativeFrame f;
	if (NativeFrameNow(f))
		gCanvasRect = {f.cx0, f.cy0, f.cx1, f.cy1};
	InvalidateCanvas();
	ViewLog("overlay on", -1);
	return 100;
}

// text: "0" and "1" the document's top left on screen, "2" screen pixels per
// document pixel (x1000), "3" 100, "4" 1 if the overlay is showing, "5" 1 if
// ZBrush's display is read (else -1), "14" to "16" the layout's ratio, x and
// y, "17" blits seen, "21" composited blits a second, "22" and "39" 1 if
// ZBrush's camera reads, "32" percent of the document showing empty canvas,
// "33" its model pixels, "34" to "37" the last view match (score, shift x,
// shift y, view showing), "38" 1 while Adjust Image is on.
ZFUNC RSOverlayInfo(char* text, double, char*, int, char*, int, char**)
{
	const int which = text ? atoi(text) : -1;
	switch (which) {
	case 0: return static_cast<float>(gOverlay.screenX);
	case 1: return static_cast<float>(gOverlay.screenY);
	case 2: return static_cast<float>(floor(gOverlay.pixelsPerDoc * 1000 + 0.5));
	case 3: return 100;
	case 4: return gOverlayWnd && gOverlay.visible ? 1.0f : 0.0f;
	case 5: return gNativeOk ? 1.0f : -1.0f;
	case 14: return static_cast<float>(gOverlay.ratio);
	case 15: return static_cast<float>(gOverlay.px);
	case 16: return static_cast<float>(gOverlay.py);
	case 17: return static_cast<float>(gBlits);
	case 21: return static_cast<float>(floor(gFps + 0.5));
	case 22: case 39: return gCamOk || (gNativeOk && !gOverlay.visible) ? 1.0f : 0.0f;
	case 32: return static_cast<float>(floor(gMagentaShare + 0.5));
	case 33: return static_cast<float>(gModelPixels);
	case 34: return static_cast<float>(gViewScore);
	case 35: return static_cast<float>(gViewShiftX);
	case 36: return static_cast<float>(gViewShiftY);
	case 37: return static_cast<float>(gActiveView);
	case 38: return gAdjust ? 1.0f : 0.0f;
	}
	return -1;
}

// Clears the rotation offset (the view is back at the anchored rotation).
// Returns 1 if there was one, else 0.
ZFUNC RSOverlayResetOffset(char*, double, char*, int, char*, int, char**)
{
	if (!gOverlayLockReady)
		return 0;
	EnterCriticalSection(&gOverlayLock);
	const bool had = gOverlay.offX != 0 || gOverlay.offY != 0;
	gOverlay.offX = gOverlay.offY = 0;
	gOverlay.fix = 1;
	LeaveCriticalSection(&gOverlayLock);
	return had ? 1 : 0;
}

// text: "name value" sets a display setting and returns it: "mode" (0
// Classic, 1 PureRef), "left" (PureRef panel on the left), "multi" (two
// views in the panel), "auto3d" (3D Auto Track), "a" and "b" (the two views,
// slots 0-5), "back" (the
// grey shown around the panel), "gamma" and "sat" (the reference's gamma
// and saturation in percent), "modelop" (Model Opacity in percent), "zoomout"
// (Multiview's Zoom Out in percent, 100-1000). The value "-1" toggles mode, left and multi
// and steps a and b to the next view. "name" alone returns the setting.
ZFUNC RSDisplay(char* text, double, char*, int, char*, int, char**)
{
	char name[16] = {0};
	int value = -2;
	if (!text || sscanf(text, "%15s %d", name, &value) < 1)
		return -1;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	LoadDisplay();
	if (strcmp(name, "cell") == 0) {
		// "cell i" returns cell i's view (-1 none); "cell i -1" steps it to
		// the next view (Front ... Bottom, then none).
		int cell = -1, step = 0;
		const int n = sscanf(text, "%15s %d %d", name, &cell, &step);
		float result = -2;
		if (n >= 2 && cell >= 0 && cell < 4) {
			if (n == 3 && step == -1) {
				gCells[cell] = (gCells[cell] + 2) % 7 - 1;
				SaveDisplay();
				gRedrawPending = true;
			}
			result = static_cast<float>(gCells[cell]);
		}
		LeaveCriticalSection(&gOverlayLock);
		if (gOverlayWnd)
			PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
		return result;
	}
	int* field = strcmp(name, "mode") == 0 ? &gMode : strcmp(name, "left") == 0 ? &gPanelLeft :
		strcmp(name, "multi") == 0 ? &gMulti : strcmp(name, "a") == 0 ? &gMultiA : strcmp(name, "b") == 0 ? &gMultiB :
		strcmp(name, "auto3d") == 0 ? &gAuto3D : strcmp(name, "symmetry") == 0 ? &gSymmetry : strcmp(name, "autopersp") == 0 ? &gAutoPersp : strcmp(name, "back") == 0 ? &gBackGrey : strcmp(name, "gamma") == 0 ? &gGamma : strcmp(name, "sat") == 0 ? &gSat : strcmp(name, "modelop") == 0 ? &gModelOpacity : strcmp(name, "zoomout") == 0 ? &gCellZoomOut : nullptr;
	float result = -1;
	if (field) {
		const bool view = field == &gMultiA || field == &gMultiB;
		const bool level = field == &gBackGrey || field == &gGamma || field == &gSat || field == &gModelOpacity || field == &gCellZoomOut;
		if (value == -1 && !level)
			*field = view ? (*field + 1) % 6 : !*field;
		else if (value >= 0)
			*field = view ? value % 6 : field == &gBackGrey ? std::min(value, 255) :
				field == &gGamma ? std::max(20, std::min(value, 300)) : field == &gSat ? std::min(value, 200) :
				field == &gModelOpacity ? std::min(value, 100) : field == &gCellZoomOut ? std::max(100, std::min(value, 1000)) : value != 0;
		if (field == &gMulti && gMulti && value != -2) {
			// Multiview turned on with a view without an image above or below
			// (or the same one twice): views that have one go there instead,
			// the showing view's first.
			LoadViews();
			std::vector<int> have;
			if (gActiveView >= 0 && gActiveView < kDefaultView && gViews[gActiveView].used)
				have.push_back(gActiveView);
			for (int s = 0; s < kDefaultView; ++s)
				if (gViews[s].used && s != gActiveView)
					have.push_back(s);
			if (!gViews[gMultiA].used)
				for (int s : have)
					if (s != gMultiB || !gViews[gMultiB].used) {
						gMultiA = s;
						break;
					}
			if (!gViews[gMultiB].used || gMultiB == gMultiA)
				for (int s : have)
					if (s != gMultiA) {
						gMultiB = s;
						break;
					}
		}
		if (value != -2) {
			if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
				fprintf(f, "%lu display %s (upper %d lower %d)\n", GetTickCount(), text, gMultiA, gMultiB);
				fclose(f);
			}
			SaveDisplay();
			gRedrawPending = true;
			if (gMode == 1)
				gAdjust = false;  // Adjust Image works on the Classic view
		}
		result = static_cast<float>(*field);
	}
	LeaveCriticalSection(&gOverlayLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	return result;
}


// Auto Fit, on the worker. Heavy candidate scoring reads immutable snapshots
// and uses PPL's worker pool across available logical processors. ZBrush's
// depth plane is read directly (NativeDepth), so it needs no validation
// against the canvas first.
static bool AutoFitDepthReady(const OverlayState&)
{
	if (!gTesting)
		NativeDepth();
	return gDepth.ok;
}

static bool AutoFitFeatureModel(const OverlayState& st, auto_fit_features::Field& out, double& docStep)
{
    if(!gDepth.ok) return false;
    docStep=std::max(1.0,ceil(std::max(st.docW,st.docH)/640.0));
    const double worldStep=docStep/st.ratio;
    out.depthPixelStep=worldStep; out.epsilon=worldStep/2; out.erosion=int(ceil(20/worldStep));
    // Zoomed out, skipping alternate depth pixels discards features that
    // already occupy only a few pixels. Retain them at the fine level.
    out.sampleStride=worldStep>4?1:2;
    out.w=int(ceil(st.docW/docStep)); out.h=int(ceil(st.docH/docStep));
    if(out.w<16 || out.h<16) return false;
    out.image.assign(size_t(out.w)*out.h,0); out.mask.assign(out.image.size(),0);
    const size_t bytes=size_t(gDepth.w-1)*gDepth.stride+kDepthTypeSize[gDepth.type];
    std::vector<unsigned char> row(bytes);
    int points=0;
    for(int y=0;y<out.h;++y) {
        const int by=int((y+.5)*docStep*gDepth.scale);
        if(by<0 || by>=gDepth.h || !ReadOwn(gDepth.base+by*gDepth.pitch,row.data(),bytes)) continue;
        for(int x=0;x<out.w;++x) {
            const int bx=int((x+.5)*docStep*gDepth.scale);
            if(bx<0 || bx>=gDepth.w) continue;
            const double value=DepthValue(row.data()+bx*gDepth.stride,gDepth.type);
            if(!std::isfinite(value) || fabs(value)>=1e6 || DepthSame(value,gDepth.bg)) continue;
            const size_t i=size_t(y)*out.w+x;
            out.image[i]=value/st.ratio; out.mask[i]=1; ++points;
        }
    }
    if(points<100) return false;
    auto_fit_features::ShadeDepth(out);
    auto_fit_features::Gradients(out,2/worldStep);
    return true;
}

// The whole photo resampled into w x h. The edges are mirrored for the
// filter: by default GDI+ blends the outer pixels with what is beneath (white
// here), and on a black-background photo (DeathClaw Front.jpg) that border no
// longer agreed with a background fit, so the silhouette was never extracted
// (registration error 1e9), and it put false edges round the feature photo.
static bool DrawResampled(Gdiplus::Graphics& draw, Gdiplus::Bitmap& source, double w, double h)
{
	draw.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
	Gdiplus::ImageAttributes edges;
	edges.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
	return draw.DrawImage(&source,Gdiplus::RectF(0,0,Gdiplus::REAL(w),Gdiplus::REAL(h)),0,0,
		Gdiplus::REAL(source.GetWidth()),Gdiplus::REAL(source.GetHeight()),Gdiplus::UnitPixel,&edges) == Gdiplus::Ok;
}

static bool AutoFitFeaturePhoto(Gdiplus::Bitmap& source,auto_fit_features::Field& out,double& q)
{
	q=std::min(1.0,768.0/std::max(source.GetWidth(),source.GetHeight()));
	out.w=int(ceil(source.GetWidth()*q)); out.h=int(ceil(source.GetHeight()*q));
	Gdiplus::Bitmap thumbnail(out.w,out.h,PixelFormat24bppRGB);
	{
		Gdiplus::Graphics draw(&thumbnail); draw.Clear(Gdiplus::Color(255,255,255));
		if(!DrawResampled(draw,source,out.w,out.h)) return false;
	}
	Gdiplus::BitmapData bits;
	Gdiplus::Rect rect(0,0,out.w,out.h);
	if(thumbnail.LockBits(&rect,Gdiplus::ImageLockModeRead,PixelFormat24bppRGB,&bits)!=Gdiplus::Ok) return false;
	out.image.resize(size_t(out.w)*out.h); out.epsilon=2/q;
	for(int y=0;y<out.h;++y) {
		const auto row=static_cast<const unsigned char*>(bits.Scan0)+y*bits.Stride;
		for(int x=0;x<out.w;++x) out.image[size_t(y)*out.w+x]=.114*row[3*x]+.587*row[3*x+1]+.299*row[3*x+2];
	}
	thumbnail.UnlockBits(&bits);
	auto_fit_features::Gradients(out,2*q);
	return true;
}

// Outline-profile registration (AutoFitProfile.h) on the validated depth
// and the full photo. Placement (width, X, Y, turn) and the profile pose
// (canvas = s R photo + t, photo in profile-grid pixels) convert exactly.
struct AutoFitProfileRun {
	auto_fit_profile::Side sides[2]; bool ready[2] = {}, photoOutline = false;
	double q = 1, base = 1, r = 1; int iw = 0, ih = 0;
};
static auto_fit_profile::Pose AutoFitProfilePose(const OverlayState& st, const AutoFitProfileRun& run, double sx, double x, double y, double radians)
{
	const double k = run.base*sx, c = cos(radians), s = sin(radians), hx = run.r*k*run.iw*.5, hy = run.r*k*run.ih*.5;
	auto_fit_profile::Pose p; p.s = run.r*k/run.q; p.angle = radians;
	p.tx = st.px+run.r*(st.docW*.5+x-st.ax-st.offX)-(c*hx-s*hy);
	p.ty = st.py+run.r*(st.docH*.5+y-st.ay-st.offY)-(s*hx+c*hy);
	return p;
}
static void AutoFitProfilePlacement(const OverlayState& st, const AutoFitProfileRun& run, const auto_fit_profile::Pose& p,
	double& sx, double& x, double& y, double& radians)
{
	const double k = p.s*run.q/run.r, c = cos(p.angle), s = sin(p.angle), hx = run.r*k*run.iw*.5, hy = run.r*k*run.ih*.5;
	sx = k/run.base; radians = p.angle;
	x = (p.tx+c*hx-s*hy-st.px)/run.r-st.docW*.5+st.ax+st.offX;
	y = (p.ty+s*hx+c*hy-st.py)/run.r-st.docH*.5+st.ay+st.offY;
}
static bool AutoFitProfilePrepare(const OverlayState& st, Gdiplus::Bitmap& source, int iw, int ih, AutoFitProfileRun& run)
{
	if (!gDepth.ok || st.docW < 32 || st.docH < 32 || st.docW > 16384 || st.docH > 16384) return false;
	// One model sample per canvas pixel up to 2048-pixel documents; larger
	// documents are sampled every `cell` pixels so the nearest-point grid
	// stays near 2048 x 2048 (about 130 MB at 1 for a 4K canvas).
	const double cell = std::max(1.0,ceil(std::max(st.docW,st.docH)/2048.0));
	const int mw = int(ceil(st.docW/cell)), mh = int(ceil(st.docH/cell));
	std::vector<unsigned char> model(size_t(mw)*mh, 0);
	const size_t bytes = size_t(gDepth.w-1)*gDepth.stride+kDepthTypeSize[gDepth.type];
	std::vector<unsigned char> row(bytes);
	for (int y = 0; y < mh; ++y) {
		const int by = int((y+.5)*cell*gDepth.scale);
		if (by < 0 || by >= gDepth.h || !ReadOwn(gDepth.base+by*gDepth.pitch,row.data(),bytes)) continue;
		for (int x = 0; x < mw; ++x) {
			const int bx = int((x+.5)*cell*gDepth.scale);
			if (bx < 0 || bx >= gDepth.w) continue;
			const double value = DepthValue(row.data()+bx*gDepth.stride,gDepth.type);
			model[size_t(y)*mw+x] = std::isfinite(value) && fabs(value) < 1e6 && !DepthSame(value,gDepth.bg);
		}
	}
	// Large photos are profiled at up to 1600 pixels; the pose carries q.
	run.q = std::min(1.0,1600.0/std::max(iw,ih)); run.iw = iw; run.ih = ih;
	run.base = std::min(st.docW/iw,st.docH/ih); run.r = st.ratio*st.fix;
	const int pw = run.q < 1 ? int(ceil(iw*run.q)) : iw, ph = run.q < 1 ? int(ceil(ih*run.q)) : ih;
	std::unique_ptr<Gdiplus::Bitmap> thumbnail;
	if (run.q < 1) {
		thumbnail = std::make_unique<Gdiplus::Bitmap>(pw,ph,PixelFormat24bppRGB);
		Gdiplus::Graphics draw(thumbnail.get());
		if (!DrawResampled(draw,source,pw,ph)) return false;
	}
	Gdiplus::Bitmap& pixels = thumbnail ? *thumbnail : source;
	Gdiplus::BitmapData bits; Gdiplus::Rect rect(0,0,pw,ph);
	if (pixels.LockBits(&rect,Gdiplus::ImageLockModeRead,PixelFormat24bppRGB,&bits) != Gdiplus::Ok) return false;
	const auto photo = auto_fit_profile::PhotoMask(static_cast<const unsigned char*>(bits.Scan0),bits.Stride,pw,ph);
	pixels.UnlockBits(&bits);
	if (photo.mask.empty()) return false;
	// Figure/ground exists when some, but not all, of the photo differs from
	// its border colour. Random noise leaves the mask empty.
	const double foreground = double(std::count(photo.mask.begin(),photo.mask.end(),1))/photo.mask.size();
	run.photoOutline = foreground > .01 && foreground < .99;
	bool any = false;
	for (int i = 0; i < 2; ++i)
		any |= run.ready[i] = auto_fit_profile::Prepare(run.sides[i],i ? -1 : 1,model,mw,mh,cell,photo,pw,ph);
	return any;
}

static int AutoFitOnOverlay()
{
	OverlayState st;
	AdjustState before;
	std::string path;
	int slot, iw, ih;
	{
		EnterCriticalSection(&gOverlayLock);
		st = gOverlay; before = AdjustNow(); slot = gActiveView;
		iw = gImgW; ih = gImgH; path = gOverlayPath;
		const int error = !st.visible ? -1 : gMode == 1 ? -2 :
			(slot < 0 || slot >= kDefaultView || gViewAway || iw < 1 || ih < 1) ? -3 : 0;
		LeaveCriticalSection(&gOverlayLock);
		if (error) return error;
	}
	if (gKeyShare.empty() || st.ratio <= 0 || st.fix <= 0 || !AutoFitDepthReady(st)) return -4;
	// Sample a fresh model, independent of the reference's old placement.
	View grid;
	grid.cell = st.docW / 200.0;
	if (grid.cell <= 0 || st.docH <= 0 || st.docH / grid.cell > 2000) return -4;
	grid.gw = 400; grid.gh = static_cast<int>(ceil(st.docH * 2 / grid.cell));
	grid.u0 = -st.docW * 0.5; grid.v0 = -st.docH * 0.5;
	std::vector<unsigned char> sampled;
	// Validated depth retains the model beneath a palette; captured colour
	// there is the palette itself and cannot supply the fitting silhouette.
	SampleSilhouette(st, st.offX, st.offY, grid, sampled, true);
	// The model as the canvas shows it now, before off-screen cells are
	// borrowed from the saved outline: most of it must be on screen. Build
	// 277, zoomed in close (the framing had not applied): 33379 cells
	// borrowed, and the features, seeing a sliver, found a meaningless
	// "perfect" match (gain .95, no rival) turned 98 degrees, and applied it.
	const size_t seenModel=std::count(sampled.begin(),sampled.end(),2);
	const size_t completed=CompleteFitSilhouette(grid,gViews[slot],sampled);
	const size_t wholeModel=std::count(sampled.begin(),sampled.end(),2);
	auto_fit::Shape model;
	model.w = grid.gw; model.h = grid.gh; model.mask.resize(sampled.size());
	int boundary = 0, unseen = 0;
	for (int y = 1; y < grid.gh-1; ++y) for (int x = 1; x < grid.gw-1; ++x) {
		const int i = y*grid.gw+x;
		model.mask[i] = sampled[i] == 2;
		if (sampled[i] != 2) continue;
		const int n[] = {i-1,i+1,i-grid.gw,i+grid.gw};
		bool edge = false, unknown = false;
		for (int j : n) { edge = edge || sampled[j] != 2; unknown = unknown || !sampled[j]; }
		boundary += edge; unseen += edge && unknown;
	}
	if (FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
		fprintf(f,"%lu auto fit silhouette: %d boundary cells, %d unknown, %zu completed from saved view %d\n",
			GetTickCount(),boundary,unseen,completed,slot);
		fclose(f);
	}
	if (FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
		fprintf(f,"%lu auto fit model on screen: %zu of %zu cells\n",GetTickCount(),seenModel,wholeModel);
		fclose(f);
	}
	if (boundary < 30 || seenModel < wholeModel/2) return -5;
	auto_fit::Clean(model.mask,model.w,model.h);
	if (!auto_fit::Prepare(model)) return -5;
	// Downsample before reading pixels, so very large photos don't allocate
	// a second full-resolution bitmap. q maps original photo pixels to these.
	StartGdiplus();
	Gdiplus::Bitmap source(ResolveImage(path).c_str());
	if (source.GetLastStatus() != Gdiplus::Ok || source.GetWidth() != UINT(iw) || source.GetHeight() != UINT(ih)) return -6;
	const double q = std::min(1.0,320.0/std::max(iw,ih));
	const int pw = std::max(8,int(ceil(iw*q))), ph = std::max(8,int(ceil(ih*q)));
	Gdiplus::Bitmap thumbnail(pw,ph,PixelFormat24bppRGB);
	{
		Gdiplus::Graphics graphics(&thumbnail);
		graphics.Clear(Gdiplus::Color(255,255,255));
		if (!DrawResampled(graphics,source,iw*q,ih*q)) return -6;
	}
	Gdiplus::BitmapData bits;
	Gdiplus::Rect rect(0,0,pw,ph);
	if (thumbnail.LockBits(&rect,Gdiplus::ImageLockModeRead,PixelFormat24bppRGB,&bits) != Gdiplus::Ok) return -6;
	std::vector<unsigned char> pixels(size_t(pw)*ph*3);
	for (int y=0;y<ph;++y) memcpy(pixels.data()+size_t(y)*pw*3,static_cast<BYTE*>(bits.Scan0)+y*bits.Stride,pw*3);
	thumbnail.UnlockBits(&bits);
	auto_fit::Shape photo;
	const bool photoShape=auto_fit::Photo(pixels,pw,ph,photo);
	if(!photoShape) { photo.cx=(pw-1)*.5; photo.cy=(ph-1)*.5; }
	const double base = std::min(st.docW/iw,st.docH/ih);
	const double angle = st.imgRot*kPi/180, c = cos(angle), s = sin(angle);
	const double fx = ((photo.cx+0.5)/q-iw*0.5)*base*st.imgSX;
	const double fy = ((photo.cy+0.5)/q-ih*0.5)*base*st.imgSY;
	auto_fit::Fit initial;
	initial.scale = base*sqrt(st.imgSX*st.imgSY)*st.fix/q/grid.cell;
	initial.angle = angle;
	initial.x = (st.ax+st.offX+st.fix*(st.docW*0.5+st.imgX+c*fx-s*fy-st.ax-st.offX)-grid.u0)/grid.cell-0.5;
	initial.y = (st.ay+st.offY+st.fix*(st.docH*0.5+st.imgY+s*fx+c*fy-st.ay-st.offY)-grid.v0)/grid.cell-0.5;
	const DWORD started = GetTickCount();
	const auto_fit::Fit fit = photoShape ? auto_fit::Search(photo,model,&initial) : initial;
	if (FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
		fprintf(f,"%lu auto fit registration: error %.6f, scale %.6f, angle %.3f, centre %.3f %.3f; photo shape %d (%dx%d, area %.0f, edge %zu), model %dx%d area %.0f edge %zu; error at the starting placement %.6f\n",
			GetTickCount(),fit.error,fit.scale,fit.angle*180/kPi,fit.x,fit.y,photoShape?1:0,pw,ph,double(photo.area),photo.edge.size(),
			model.w,model.h,double(model.area),model.edge.size(),photoShape?auto_fit::Score(photo,model,initial):-1.0);
		fclose(f);
	}
	const double scale = fit.scale*grid.cell*q/st.fix/base;
	if (!std::isfinite(scale) || scale < 0.001 || scale > 10) return -7;
	const double dx = ((photo.cx+0.5)/q-iw*0.5)*base*scale;
	const double dy = ((photo.cy+0.5)/q-ih*0.5)*base*scale;
	const double co=cos(fit.angle), si=sin(fit.angle);
	const double ux=grid.u0+(fit.x+0.5)*grid.cell, uy=grid.v0+(fit.y+0.5)*grid.cell;
	const double cx=st.ax+st.offX+(ux-st.ax-st.offX)/st.fix-co*dx+si*dy;
	const double cy=st.ay+st.offY+(uy-st.ay-st.offY)/st.fix-si*dx-co*dy;
	double finalScale=scale,finalX=cx-st.docW*.5,finalY=cy-st.docH*.5,finalAngle=fit.angle;
	bool featureFit=false,featureEvidence=false,featureJudged=false;
	auto_fit_features::Field modelFeatures,photoFeatures;
	double docStep=0,featureQ=0;
	if(AutoFitFeatureModel(st,modelFeatures,docStep) && AutoFitFeaturePhoto(source,photoFeatures,featureQ)) {
		// The depth reader selects a pixel by floor(). Its actual centre can
		// differ from the requested sample point by half a depth pixel when
		// the sampling stride is even. Carry that origin through registration.
		const double featureOrigin=(floor(docStep*gDepth.scale*.5)+.5)/gDepth.scale-docStep*.5;
		auto_fit::Fit seed;
		seed.scale=base*scale*st.ratio*st.fix/(featureQ*docStep);
		seed.angle=fit.angle;
		seed.x=(st.px+st.ratio*st.fix*(cx-st.ax-st.offX)-featureOrigin)/docStep-.5;
		seed.y=(st.py+st.ratio*st.fix*(cy-st.ay-st.offY)-featureOrigin)/docStep-.5;
		auto_fit_features::RefinementTrace refinement;
		auto registered=auto_fit_features::Search(photoFeatures,modelFeatures,seed,&refinement);
		const auto originalEvidence=auto_fit_features::Assess(photoFeatures,modelFeatures,registered);
		auto_fit_geometry::Result geometry;
		if(originalEvidence.validationGain<.10 || originalEvidence.supportedRegions<3 || !originalEvidence.reliable) {
			geometry=auto_fit_geometry::Search(photoFeatures,modelFeatures,seed);
			if(geometry.reliable) {registered=geometry.fit;refinement.after=registered;}
			if(FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
				fprintf(f,"%lu auto fit exterior geometry: parts %d score %.6f reliable %d scale %.6f centre %.3f %.3f turn %.3f\n",
					GetTickCount(),geometry.parts,geometry.score,geometry.reliable?1:0,geometry.fit.scale,geometry.fit.x,geometry.fit.y,geometry.fit.angle*180/kPi);
				fclose(f);
			}
		}
		if(FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
			fprintf(f,"%lu auto fit edge-profile refinement: turn %.3f -> %.3f scale %.6f -> %.6f centre %.3f %.3f -> %.3f %.3f\n",
				GetTickCount(),refinement.before.angle*180/kPi,refinement.after.angle*180/kPi,refinement.before.scale,refinement.after.scale,
				refinement.before.x,refinement.before.y,refinement.after.x,refinement.after.y);
			for(const auto& b:refinement.basins)
				fprintf(f,"%lu auto fit basin: score %.4f gain %.4f validation %.4f regions %d reliable %d, scale %.4f turn %.2f centre %.1f %.1f\n",
					GetTickCount(),b.score,b.evidence.gain,b.evidence.validationGain,b.evidence.supportedRegions,b.evidence.reliable?1:0,
					b.fit.scale,b.fit.angle*180/kPi,b.fit.x,b.fit.y);
			fclose(f);
		}
		const double confidence=auto_fit_features::Score(photoFeatures,auto_fit_features::Samples(modelFeatures),registered,1,false);
		const auto evidence=auto_fit_features::Assess(photoFeatures,modelFeatures,registered);
		{
			// Diagnostic (not deciding): the same evidence at the placement
			// Auto Fit started from.
			auto_fit::Fit current;
			current.scale=base*sqrt(st.imgSX*st.imgSY)*st.ratio*st.fix/(featureQ*docStep);
			current.angle=st.imgRot*kPi/180;
			current.x=(st.px+st.ratio*st.fix*(st.docW*.5+st.imgX-st.ax-st.offX)-featureOrigin)/docStep-.5;
			current.y=(st.py+st.ratio*st.fix*(st.docH*.5+st.imgY-st.ay-st.offY)-featureOrigin)/docStep-.5;
			const auto atCurrent=auto_fit_features::Assess(photoFeatures,modelFeatures,current);
			if(FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
				fprintf(f,"%lu auto fit evidence at the starting placement: score %.6f gain %.6f validation %.6f coverage %.3f regions %d reliable %d outline gain %.6f peaks %.6f %.6f (scale %.6f centre %.3f %.3f turn %.3f)\n",
					GetTickCount(),auto_fit_features::Score(photoFeatures,auto_fit_features::Samples(modelFeatures),current,1,false),
					atCurrent.gain,atCurrent.validationGain,atCurrent.coverage,atCurrent.supportedRegions,atCurrent.reliable?1:0,
					atCurrent.outlineGain,atCurrent.outlinePeak,atCurrent.featurePeak,current.scale,current.x,current.y,st.imgRot);
				fclose(f);
			}
		}
		// Evidence counts only when it is distinct: well above what clearly
		// different placements reach on the same photo (its texture can match
		// anything a little). MEASURED, build 252 cases: Dafoe Front, gain .47
		// at the fit vs at most .30 among far basins (1.6x); half-modelled
		// DeathClaw Front blockout, every basin weak, a 25-degree pose at gain
		// .20 vs .185 for a 42-degree one (1.09x) and passing "reliable", so
		// applied badly wrong (the owner had to delete and re-add the view).
		// Build 275, a creature Front photo over a mannequin blockout zoomed
		// in past the canvas edge: gain .27 vs .195 (1.37x) passed the old
		// 1.3x and applied badly wrong (width 2.18, turned 9 degrees), where
		// the whole model on screen had found nothing distinct and the
		// partial-model search placed it well. Distinct now needs 1.45x and
		// a gain of at least .32.
		double rival=0;
		const double extent=registered.scale*hypot(double(photoFeatures.w),double(photoFeatures.h));
		for(const auto& b:refinement.basins) {
			const bool away=fabs(remainder(b.fit.angle-registered.angle,2*kPi))>10*kPi/180 ||
				fabs(log(b.fit.scale/registered.scale))>.2 || hypot(b.fit.x-registered.x,b.fit.y-registered.y)>.1*extent;
			if(away) rival=std::max(rival,b.evidence.gain);
		}
		const bool distinct=evidence.gain>=1.45*rival && evidence.gain>=.32;
		featureJudged=evidence.reliable;
		for(const auto& b:refinement.basins) featureJudged=featureJudged || b.evidence.reliable;
		featureFit=std::isfinite(registered.error) && (geometry.reliable || (evidence.reliable && distinct));
		featureEvidence=featureFit && evidence.reliable && distinct;
		if(FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
			fprintf(f,"%lu auto fit whole-model gradients (pyramid search): score %.6f confidence %.6f (seed %.6f), %s, scale %.6f angle %.3f centre %.3f %.3f\n",
				GetTickCount(),1-registered.error,confidence,auto_fit_features::Score(photoFeatures,auto_fit_features::Samples(modelFeatures),seed),
				featureFit?"accepted":"not enough evidence",registered.scale,registered.angle*180/kPi,registered.x,registered.y);
			fclose(f);
		}
		if(FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
			fprintf(f,"%lu auto fit independent evidence: gain %.6f validation %.6f coverage %.3f regions %d reliable %d, best far rival gain %.6f, distinct %d\n",
				GetTickCount(),evidence.gain,evidence.validationGain,evidence.coverage,evidence.supportedRegions,evidence.reliable?1:0,rival,distinct?1:0);
			fprintf(f,"%lu auto fit outline evidence: gain %.6f outline peak %.6f interior peak %.6f\n",
				GetTickCount(),evidence.outlineGain,evidence.outlinePeak,evidence.featurePeak);
			fclose(f);
		}
		if(featureFit) {
			finalScale=registered.scale*featureQ*docStep/(base*st.ratio*st.fix);
			finalAngle=registered.angle;
			finalX=st.ax+st.offX+((registered.x+.5)*docStep+featureOrigin-st.px)/(st.ratio*st.fix)-st.docW*.5;
			finalY=st.ay+st.offY+((registered.y+.5)*docStep+featureOrigin-st.py)/(st.ratio*st.fix)-st.docH*.5;
		}
	}
	// The outline profile is an independent proposal for side views only
	// (Right, Left), where the left/right outline is the face profile. It
	// replaces the result above only when more of the model's profile band
	// lies on the photo outline (both judged by the same coverage). MEASURED
	// in AutoFitProfile.h. Build 251 also tried it on Front: on a half-
	// modelled DeathClaw blockout the one modelled arm matched the photo's
	// outline (coverage .652 vs .125) and replaced a feature fit that had
	// independent evidence with a badly wrong placement.
	{
		AutoFitProfileRun run;
		const DWORD profileStarted = GetTickCount();
		const bool sideView = slot == 2 || slot == 3;  // kViewCodes order: Front Back Right Left Top Bottom
		if (AutoFitProfilePrepare(st,source,iw,ih,run) && sideView) {
			auto_fit_profile::Result best;
			double current = 0;
			const bool currentValid = featureFit || (photoShape && unseen<=boundary*.08 && std::isfinite(fit.error) && fit.error<=.035);
			for (int i = 0; i < 2; ++i) if (run.ready[i]) {
				const double nominal = run.r*run.base/run.q;
				const auto side = auto_fit_profile::FitSide(run.sides[i],nominal);
				if (side.ok && side.coverage > best.coverage) best = side;
				if (currentValid)
					current = std::max(current,auto_fit_profile::Coverage(run.sides[i],AutoFitProfilePose(st,run,finalScale,finalX,finalY,finalAngle)));
			}
			const bool useProfile = best.ok && best.coverage >= .25 && best.coverage > current+.05;
			double px=0,py=0,ps=0,pa=0,gx=0,gy=0,gs=0,ga=0;
			if (best.ok) { AutoFitProfilePlacement(st,run,best.pose,ps,px,py,pa); AutoFitProfilePlacement(st,run,best.global,gs,gx,gy,ga); }
			if (FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
				fprintf(f,"%lu auto fit outline profile: side %d coverage %.3f (current %.3f%s), scale %.6f x %.3f y %.3f turn %.3f, %s, %lu ms; band stage coverage %.3f scale %.6f x %.3f y %.3f turn %.3f\n",
					GetTickCount(),best.side,best.coverage,current,currentValid?"":" invalid",ps,px,py,pa*180/kPi,
					useProfile?"used":"not used",GetTickCount()-profileStarted,best.globalCoverage,gs,gx,gy,ga*180/kPi);
				fclose(f);
			}
			if (useProfile) { finalScale=ps; finalX=px; finalY=py; finalAngle=pa; featureFit=true; }
		}
		// Outline-based matches need an outline. On random noise the
		// exterior geometry (Dafoe Right: reliable 1, score .697) and the
		// silhouette fallback (DeathClaw side: error .027 < .035) both
		// "matched"; neither had independent feature evidence. Without
		// figure/ground in the photo, only a fit with that evidence stands.
		if (!run.photoOutline && !featureEvidence) {
			if (FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
				fprintf(f,"%lu auto fit rejected: the photo has no figure/ground outline and no independent feature evidence\n",GetTickCount());
				fclose(f);
			}
			return -7;
		}
	}
	// Features judged and were ambiguous: the model may be only part of the
	// subject (AutoFit.h, PartialSearch). Used when its best placement is
	// distinct from every clearly different one.
	if(!featureFit && featureJudged && photoShape && unseen<=boundary*.08) {
		const DWORD partialStarted=GetTickCount();
		const auto partial=auto_fit::PartialSearch(photo,auto_fit::PartialPrepare(model),&initial);
		const bool distinct=std::isfinite(partial.score) && partial.score<1 && partial.rival>=1.1*partial.score;
		const double ps=partial.fit.scale*grid.cell*q/st.fix/base;
		const double pdx=((photo.cx+0.5)/q-iw*0.5)*base*ps, pdy=((photo.cy+0.5)/q-ih*0.5)*base*ps;
		const double pc=cos(partial.fit.angle), pn=sin(partial.fit.angle);
		const double pux=grid.u0+(partial.fit.x+0.5)*grid.cell, puy=grid.v0+(partial.fit.y+0.5)*grid.cell;
		const double pcx=st.ax+st.offX+(pux-st.ax-st.offX)/st.fix-pc*pdx+pn*pdy;
		const double pcy=st.ay+st.offY+(puy-st.ay-st.offY)/st.fix-pn*pdx-pc*pdy;
		if (FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
			fprintf(f,"%lu auto fit partial model: score %.4f rival %.4f (%.2fx), %s, scale %.6f x %.3f y %.3f turn %.3f, %lu ms\n",
				GetTickCount(),partial.score,partial.rival,partial.rival/std::max(1e-9,partial.score),distinct?"used":"not distinct",
				ps,pcx-st.docW*.5,pcy-st.docH*.5,partial.fit.angle*180/kPi,GetTickCount()-partialStarted);
			fclose(f);
		}
		if(distinct && std::isfinite(ps) && ps>.001 && ps<10) {
			finalScale=ps; finalX=pcx-st.docW*.5; finalY=pcy-st.docH*.5; finalAngle=partial.fit.angle; featureFit=true;
		}
	}
	// The silhouette alone is the fallback only where the features cannot
	// judge (no reliable evidence at any basin: a flat or untextured photo).
	// Its area term assumes a complete model: on the half-modelled DeathClaw
	// Front blockout it shrank the full-body photo to the half's area (61%,
	// turned 39 degrees) at error .027 < .035, while the owner's placement
	// scored .074. There the features judged (reliable at several basins)
	// and found nothing distinct: refuse.
	if(!featureFit && (featureJudged || !photoShape || unseen>boundary*.08 || !std::isfinite(fit.error) || fit.error>.035)) {
		if (FILE* f=_wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
			fprintf(f,"%lu auto fit rejected: no distinct feature fit%s\n",GetTickCount(),featureJudged?" (features judged and were ambiguous, so the silhouette alone is not used)":"");
			fclose(f);
		}
		return -7;
	}
	if(!std::isfinite(finalScale) || finalScale<.001 || finalScale>10) return -7;
	EnterCriticalSection(&gOverlayLock);
	// Do not overwrite a newer manual placement or a changed view.
	if (gActiveView != slot || gViewAway || !(AdjustNow() == before) || !gOverlay.visible || gMode == 1 ||
		gOverlay.ratio != st.ratio || gOverlay.px != st.px || gOverlay.py != st.py || gOverlayPath != path) {
		LeaveCriticalSection(&gOverlayLock); return -9;
	}
	AdjustRemember(before);
	const double degrees = finalAngle*180/kPi;
	AdjustApply({finalScale,finalScale,finalX,finalY,degrees-360*floor((degrees+180)/360)});
	gAdjustDrag = 0;
	SaveAdjustToView(); gRedrawPending = true;
	const auto applied=AdjustNow();
	LeaveCriticalSection(&gOverlayLock);
	if (FILE* f = _wfopen((DataFolder()+L"nav_log.txt").c_str(),L"ab")) {
		fprintf(f,"%lu auto fit view %d: error %.6f, scale %.6f, x %.3f y %.3f turn %.3f, %lu ms, %u logical processors available\n",
			GetTickCount(),slot,fit.error,applied.sx,applied.x,applied.y,applied.rot,GetTickCount()-started,std::thread::hardware_concurrency());
		fclose(f);
	}
	PostMessageW(gOverlayWnd,WM_RS_REDRAW,0,0);
	return 1;
}

// After the script set the camera to frame the model (TransformSet to the
// view's anchor), on ZBrush's thread: has ZBrush repaint the canvas until
// what Auto Fit reads is of that view. That is ZBrush's camera at the target
// (want: scale, x, y; build 277 pressed Transform:Fit, which a script's press
// did not apply before the fit, so it fitted the close-up while this check,
// comparing only Jef's camera with ZBrush's, passed), a canvas blit since
// (the camera, gOverlay, and the key are taken at each blit), gOverlay at it, and
// the screen matching ZBrush's render (few pixels in the viewport the key
// calls neither model nor background, as a stale screen would make most of
// them), twice in a row. 1 when settled, 0 after 3 s.
static int SettleFramedView(const double want[3])
{
	const DWORD t0 = GetTickCount();
	int good = 0, tries = 0;
	double share = 1;
	while (GetTickCount() - t0 < 3000) {
		const LONG composed = gComposed;
		InvalidateCanvas();
		if (gZBrushWnd)
			UpdateWindow(gZBrushWnd);
		++tries;
		double pos[3], sc[3], m[9];
		bool camera = false, there = false;
		if (zbn::Camera(pos, sc, m) && gAnchorScale > 0) {
			there = fabs(sc[0] - want[0]) <= 1e-4 * std::max(1.0, fabs(want[0])) && fabs(pos[0] - want[1]) <= .05 && fabs(pos[1] - want[2]) <= .05;
			EnterCriticalSection(&gOverlayLock);
			camera = fabs(gOverlay.ratio - sc[0] / gAnchorScale) <= 1e-9 * std::max(1.0, gOverlay.ratio) &&
				gOverlay.px == pos[0] && gOverlay.py == pos[1];
			LeaveCriticalSection(&gOverlayLock);
		}
		size_t neither = 0, all = 0;
		AcquireSRWLockShared(&gKeyLock);
		if (gKeyLiveW > 0 && gKeyLiveH > 0) {
			int vx0, vy0, vx1, vy1;
			ViewportRect(gKeyLiveW, gKeyLiveH, vx0, vy0, vx1, vy1);
			for (int y = vy0; y < vy1; y += 2)
				for (int x = vx0; x < vx1; x += 2) {
					neither += gKeyLive[static_cast<size_t>(y) * gKeyLiveW + x] == 128;
					++all;
				}
		}
		ReleaseSRWLockShared(&gKeyLock);
		share = all ? static_cast<double>(neither) / all : 1;
		const bool ok = there && gComposed != composed && camera && share < 0.2;
		good = ok ? good + 1 : 0;
		if (good >= 2)
			break;
		Sleep(40);
	}
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu auto fit framing: %s after %lu ms, %d repaints, %.1f%% of the viewport neither model nor background\n",
			GetTickCount(), good >= 2 ? "settled" : "did not settle", GetTickCount() - t0, tries, 100 * share);
		fclose(f);
	}
	return good >= 2 ? 1 : 0;
}

// text: "framed scale x y" when the script has set the camera to that view
// for the fit (the canvas is settled there first; -10 if it never gets there).
ZFUNC RSAutoFit(char* text, double, char*, int, char*, int, char**)
{
	if (!gOverlayWnd) return -1;
	double want[3];
	if (text && sscanf(text, "framed %lf %lf %lf", &want[0], &want[1], &want[2]) == 3 && !SettleFramedView(want)) return -10;
	return static_cast<float>(SendMessageW(gOverlayWnd,WM_RS_AUTOFIT,0,0));
}

// text: "1" turns Adjust Image on, "0" off (keeping the image's size and
// place for the showing view), "2" only checks whether it could go on, "3"
// (Reset) turns it off and puts every view's image back to fitted and
// centred. Returns 1, 0 if no image is showing, -1 if the overlay is not on,
// -2 in PureRef.
ZFUNC RSAdjust(char* text, double, char*, int, char*, int, char**)
{
	const int req = text ? atoi(text) : 0;
	const bool on = req == 1 || req == 2;
	if (req == 3) {
		EnsureLock();
		EnterCriticalSection(&gOverlayLock);
		LoadViews();
		gAdjust = false;
		gAdjustDrag = 0;
		for (int s = 0; s < kViewSlots; ++s) {
			gViews[s].imgSX = gViews[s].imgSY = 1;
			gViews[s].imgX = gViews[s].imgY = gViews[s].imgRot = 0;
		}
		gOverlay.imgSX = gOverlay.imgSY = 1;
		gOverlay.imgX = gOverlay.imgY = gOverlay.imgRot = 0;
		gAdjustUndo.clear();
		gAdjustRedo.clear();
		SaveViews();
		gRedrawPending = true;
		LeaveCriticalSection(&gOverlayLock);
		if (gOverlayWnd)
			PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
		ViewLog("image size and place reset", -1);
		return 1;
	}
	if (!gOverlayWnd || !gOverlay.visible) {
		gAdjust = false;
		return -1;
	}
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	float result = 1;
	if (on && gMode == 1) {
		result = -2;
	} else if (on && (gActiveView < 0 || gImgW <= 0)) {
		result = 0;
	} else if (req == 2) {
		result = 1;
	} else {
		if (!on && gAdjust)
			SaveAdjustToView();
		gAdjust = on;
		gAdjustDrag = 0;
		gRedrawPending = true;
	}
	LeaveCriticalSection(&gOverlayLock);
	PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	return result;
}

// The showing view's image, typed into the plugin's sliders: "width N" and
// "height N" (percent of the image fitted to the document), "x N" and "y N"
// (its centre's shift, anchored document pixels, as project.jref keeps it),
// "turn N" (degrees, clockwise), each kept as a step Ctrl+Z takes back; the
// name alone returns the value (-1 for width and height when no view's
// image is showing). "undo" and "redo" step back and on. Returns the value,
// 1 for undo and redo done, or 0.
ZFUNC RSImage(char* text, double, char*, int, char*, int, char**)
{
	char name[16] = {0};
	double value = 0;
	const int n = text ? sscanf(text, "%15s %lf", name, &value) : 0;
	if (n < 1)
		return 0;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	float result = -1;
	const bool showing = gActiveView >= 0 && gActiveView < kViewSlots && gViews[gActiveView].used;
	double* field = strcmp(name, "width") == 0 ? &gOverlay.imgSX : strcmp(name, "height") == 0 ? &gOverlay.imgSY :
		strcmp(name, "turn") == 0 ? &gOverlay.imgRot : strcmp(name, "x") == 0 ? &gOverlay.imgX : strcmp(name, "y") == 0 ? &gOverlay.imgY : nullptr;
	const bool turn = field == &gOverlay.imgRot, shift = field == &gOverlay.imgX || field == &gOverlay.imgY;
	const double unit = turn || shift ? 1 : 100;
	// No view's image showing (not snapped to one since the overlay started):
	// the sliders are the first view with an image's, Front's when it has
	// one, and a typed value goes into it. Build 202 left a typed value
	// nowhere while the slider kept it (a user's Width 129.4734 showed, the
	// image stayed at 100).
	int idle = -1;
	for (int i = 0; !showing && idle < 0 && i < kDefaultView; ++i)
		if (gViews[i].used)
			idle = i;
	if (!showing && idle >= 0 && field) {
		View& v = gViews[idle];
		double* vf = field == &gOverlay.imgSX ? &v.imgSX : field == &gOverlay.imgSY ? &v.imgSY : turn ? &v.imgRot : field == &gOverlay.imgX ? &v.imgX : &v.imgY;
		if (n == 2) {
			const double was = *vf * unit;
			*vf = shift ? std::max(-100000.0, std::min(100000.0, value)) : turn ? value - 360 * floor((value + 180) / 360) : std::max(0.1, std::min(10000.0, value)) / unit;
			SaveViews();
			if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
				fprintf(f, "%lu image typed into %s: %g (was %g); view %d (not showing) now width %.4f height %.4f x %.2f y %.2f turn %.3f\n", GetTickCount(), name,
					value, was, idle, 100 * v.imgSX, 100 * v.imgSY, v.imgX, v.imgY, v.imgRot);
				fclose(f);
			}
		}
		result = static_cast<float>(*vf * unit);
	} else if (!showing) {
		result = field && !shift ? -1.0f : 0.0f;
	} else if (strcmp(name, "undo") == 0 || strcmp(name, "redo") == 0) {
		result = AdjustUndo(name[0] == 'r') ? 1.0f : 0.0f;
		gRedrawPending = true;
	} else if (field && n == 2) {
		const AdjustState before = AdjustNow();
		*field = shift ? std::max(-100000.0, std::min(100000.0, value)) : turn ? value - 360 * floor((value + 180) / 360) : std::max(0.1, std::min(10000.0, value)) / unit;
		// Each typed value in the log, with the input it came from (a user
		// found the Front image's Height at 20.87, the X they had typed, and
		// nothing showed which input had taken it).
		if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
			const AdjustState a = AdjustNow();
			fprintf(f, "%lu image typed into %s: %g (was %g); view %d now width %.4f height %.4f x %.2f y %.2f turn %.3f\n", GetTickCount(), name, value,
				shift ? (field == &gOverlay.imgX ? before.x : before.y) : turn ? before.rot : 100 * (field == &gOverlay.imgSX ? before.sx : before.sy),
				gActiveView, 100 * a.sx, 100 * a.sy, a.x, a.y, a.rot);
			fclose(f);
		}
		if (!(AdjustNow() == before))
			AdjustRemember(before);
		SaveAdjustToView();
		gRedrawPending = true;
		result = static_cast<float>(*field * unit);
	} else if (field) {
		result = static_cast<float>(*field * unit);
	}
	LeaveCriticalSection(&gOverlayLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	return result;
}

// text: "rx ry rz", the view's rotation, from Live each tick. When the view
// is snapped to a slot's rotation after being away from it (or to another
// slot), that slot is shown and the model's silhouette matched. Returns
// 10 + slot when it activated one, the slot if it was already showing, or
// -1 when the rotation is no slot's.
ZFUNC RSViewTick(char* text, double, char*, int, char*, int, char**)
{
	double rx, ry, rz;
	if (!text || sscanf(text, "%lf %lf %lf", &rx, &ry, &rz) != 3)
		return -1;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	const int result = ViewTickLocked(rx, ry, rz);
	LeaveCriticalSection(&gOverlayLock);
	return static_cast<float>(result);
}

// "peek" reports the current slot and "go" activates it using the tracked
// camera. "slot" reports the view snapped to now, whether or not it has an
// image (-1: not snapped to one; -3: ZBrush's camera can't be read). "go rx ry rz" can use TransformGet if camera tracking is unavailable.
ZFUNC RSViewNow(char* text, double, char*, int, char*, int, char**)
{
	char mode[16] = {};
	double rx, ry, rz;
	const int fields = text ? sscanf(text, "%15s %lf %lf %lf", mode, &rx, &ry, &rz) : 0;
	const bool activate = strcmp(mode, "go") == 0;
	const bool hasFallback = activate && fields == 4 &&
		std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz);
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	const std::vector<int> codes = CurrentRotCodes();
	int result = -3;
	if (!gNativeOk) {
		if (hasFallback)
			result = ViewTickLocked(rx, ry, rz);
	} else if (activate) {
		gViewAway = true;
		result = ViewTickCodes(codes);
		RotSettleHere();
	} else if (strcmp(mode, "slot") == 0) {
		// The view (0-5) the camera is snapped to, image or not; -1 if none.
		result = -1;
		for (int i = 0; i < kDefaultView; ++i)
			if (AtView(codes, i))
				result = i;
	} else {
		LoadViews();
		result = -1;
		for (int i = 0; i < kDefaultView; ++i)
			if (gViews[i].used && AtView(codes, i))
				result = i;
	}
	LeaveCriticalSection(&gOverlayLock);
	return static_cast<float>(result);
}

// text: "rx ry rz". 1 if every angle is a multiple of 90 degrees (a
// snapped view), else 0.
ZFUNC RSViewSnapped(char* text, double, char*, int, char*, int, char**)
{
	double r[3];
	if (!text || sscanf(text, "%lf %lf %lf", &r[0], &r[1], &r[2]) != 3)
		return 0;
	for (double a : r)
		if (AngleDiff(a, 90 * floor(a / 90 + 0.5)) > 0.5)
			return 0;
	return 1;
}

// text: "slot rx ry rz". The other slot (0-5) already using this rotation,
// or -1.
ZFUNC RSViewOwner(char* text, double, char*, int, char*, int, char**)
{
	int slot;
	double rx, ry, rz;
	if (!text || sscanf(text, "%d %lf %lf %lf", &slot, &rx, &ry, &rz) != 4)
		return -1;
	LoadViews();
	for (int i = 0; i < kDefaultView; ++i)
		if (i != slot && gViews[i].used && SameRotation(gViews[i], rx, ry, rz))
			return static_cast<float>(i);
	return -1;
}

static int gPrepSlot = -1;
static double gPrep[6];

// text: "slot scale x y rx ry rz", the view an image is about to be loaded
// for (RSViewImage takes the path). Returns 1, or -1.
ZFUNC RSViewPrep(char* text, double, char*, int, char*, int, char**)
{
	int slot;
	double v[6];
	if (!text || sscanf(text, "%d %lf %lf %lf %lf %lf %lf", &slot, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 7 ||
			slot < 0 || slot >= kDefaultView || v[0] <= 0)
		return -1;
	gPrepSlot = slot;
	memcpy(gPrep, v, sizeof(gPrep));
	return 1;
}

// Sets a slot's anchor from RSViewPrep's values and shows it; the
// silhouette is recorded as it is now. Call with the lock.
static void AnchorSlot(int slot, const double* v)
{
	View& w = gViews[slot];
	w.used = true;
	w.scale = v[0];
	w.ax = v[1];
	w.ay = v[2];
	w.rx = v[3];
	w.ry = v[4];
	w.rz = v[5];
	const std::vector<int> codes = CurrentRotCodes();
	if (!codes.empty())
		w.codes = codes;
	w.mask.clear();
	w.gw = 0;
	SaveMask(slot);
	SaveViews();
	gActiveView = -1;
	ActivateView(slot);
}

static void SwitchProject(const std::wstring& dir);
static void WriteLink(const std::wstring& zpr);
static std::wstring gCurrentZpr;  // the ZBrush project last opened or saved

// Without a project, the first image loaded starts one in a Jef folder next
// to it. The image is copied into the project ("Front.png" ...) and stored
// by that name, so the project keeps working when moved. Returns the stored
// path (the original if it cannot be copied).
static std::string ProjectImage(int slot, const char* source)
{
	static const wchar_t* kNames[6] = {L"Front", L"Back", L"Right", L"Left", L"Top", L"Bottom"};
	const std::wstring src = Widen(source);
	if (gProjectDir.empty()) {
		const size_t slash = src.find_last_of(L"\\/");
		if (slash != std::wstring::npos) {
			// Views loaded before there was a project move into it, unless
			// that folder already holds a project.
			std::vector<View> before(gViews, gViews + kViewSlots);
			std::vector<std::wstring> paths;
			for (const View& v : before)
				paths.push_back(v.path.empty() ? L"" : ResolveImage(v.path));
			const std::wstring dir = src.substr(0, slash + 1) + L"Jef\\";
			CreateDirectoryW(dir.c_str(), nullptr);
			SwitchProject(dir);
			bool empty = true;
			for (int i = 0; i < kViewSlots; ++i)
				empty = empty && !gViews[i].used;
			if (empty) {
				for (int i = 0; i < kViewSlots; ++i) {
					if (!before[i].used || i == slot)
						continue;
					gViews[i] = before[i];
					if (i < 6 && !paths[i].empty()) {
						char utf8[MAX_PATH * 3] = {0};
						WideCharToMultiByte(CP_UTF8, 0, paths[i].c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
						gViews[i].path = ProjectImage(i, utf8);
					}
					SaveMask(i);
				}
				SaveViews();
			}
		}
	}
	if (gProjectDir.empty() || slot < 0 || slot >= 6)
		return source;
	const size_t dot = src.find_last_of(L'.');
	const std::wstring ext = dot != std::wstring::npos && src.find_last_of(L"\\/") < dot ? src.substr(dot) : L".png";
	const std::wstring name = std::wstring(kNames[slot]) + ext;
	const std::wstring dest = gProjectDir + name;
	if (_wcsicmp(dest.c_str(), src.c_str()) != 0 && !CopyFileW(src.c_str(), dest.c_str(), FALSE))
		return source;
	char utf8[MAX_PATH * 3] = {0};
	WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
	return utf8;
}

// Makes dir (with a trailing backslash) the project: remembered for next
// time, and its views and settings loaded. Caller holds the lock.
static void SwitchProject(const std::wstring& dir)
{
	gProjectTried = true;
	gProjectDir = dir;
	if (FILE* f = _wfopen((DataFolder() + L"last_project.txt").c_str(), L"wb")) {
		char utf8[MAX_PATH * 3] = {0};
		WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
		fputs(utf8, f);
		fclose(f);
	}
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		char utf8[MAX_PATH * 3] = {0};
		WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
		fprintf(f, "%lu project %s\n", GetTickCount(), utf8);
		fclose(f);
	}
	for (int i = 0; i < kViewSlots; ++i)
		gViews[i] = View();
	// No project (a ZBrush project without one): no views until an image is
	// loaded, which starts one.
	gViewsLoaded = dir.empty();
	gDisplayLoaded = false;
	LoadViews();
	LoadDisplay();
	BlankView();
	// The ZBrush project open now belongs to this one.
	if (!dir.empty() && !gCurrentZpr.empty())
		WriteLink(gCurrentZpr);
}

// ---------------------------------------------------------------------------
// ZBrush projects. ZBrush's own opens and saves of .zpr files are watched (its
// imports of CreateFileW/A and CloseHandle are pointed here), so each ZBrush
// project gets "<project>.jef" (.jref before build 266) next to it naming its Jef folder (relative to
// the project, and absolute): opening the project again, on this computer or
// another, reopens its references. A .zpr read only in part (Lightbox
// thumbnails) does not count; a project without a .jref keeps the references
// open at the time.
// ---------------------------------------------------------------------------
static CRITICAL_SECTION gZprLock;
static bool gZprReady = false;
struct ZprFile {
	HANDLE handle;
	std::wstring path;
	bool write;
	LONGLONG readEnd;  // furthest byte read (reads at an offset do not move the file position)
	bool mapped;       // read through a file mapping
};
static std::vector<ZprFile> gZprFiles;
static volatile LONG gZprCount = 0;  // gZprFiles.size(), read without the lock
typedef HANDLE(WINAPI* CreateFileWFn)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE(WINAPI* CreateFileAFn)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef BOOL(WINAPI* CloseHandleFn)(HANDLE);
static CreateFileWFn gRealCreateFileW = nullptr;
static CreateFileAFn gRealCreateFileA = nullptr;
static CloseHandleFn gRealCloseHandle = nullptr;
typedef BOOL(WINAPI* MoveFileExWFn)(LPCWSTR, LPCWSTR, DWORD);
static MoveFileExWFn gRealMoveFileExW = nullptr;

static void ProjectLog(const char* what, const std::wstring& path)
{
	char utf8[MAX_PATH * 3] = {0};
	WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu %s %s\n", GetTickCount(), what, utf8);
		fclose(f);
	}
}

static bool IsZpr(const std::wstring& path)
{
	return path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".zpr") == 0;
}

static std::wstring LinkFor(const std::wstring& zpr)
{
	return zpr.substr(0, zpr.size() - 4) + L".jef";
}

static std::wstring FolderOf(const std::wstring& path)
{
	const size_t slash = path.find_last_of(L"\\/");
	return slash == std::wstring::npos ? L"" : path.substr(0, slash + 1);
}

static bool IsFolder(const std::wstring& path)
{
	const DWORD attr = GetFileAttributesW(path.c_str());
	return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

static std::string Utf8(const std::wstring& w)
{
	char utf8[MAX_PATH * 3] = {0};
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
	return utf8;
}

// The Jef folder a link file names: relative to the link first (the
// project moved with its references), then absolute. Empty if neither.
static std::wstring ReadLink(const std::wstring& link)
{
	FILE* f = _wfopen(link.c_str(), L"rb");
	if (!f)
		return L"";
	char lines[3][1024] = {{0}};
	for (int i = 0; i < 3 && fgets(lines[i], sizeof(lines[i]), f); ++i) {
		size_t n = strlen(lines[i]);
		while (n && (lines[i][n - 1] == '\n' || lines[i][n - 1] == '\r'))
			lines[i][--n] = 0;
	}
	fclose(f);
	if (strcmp(lines[0], "Jef link") != 0 && strcmp(lines[0], "JRef link") != 0)
		return L"";
	std::wstring dir = FolderOf(link) + Widen(lines[1]);
	if (lines[1][0] && IsFolder(dir))
		return dir.back() == L'\\' ? dir : dir + L'\\';
	dir = Widen(lines[2]);
	if (lines[2][0] && IsFolder(dir))
		return dir.back() == L'\\' ? dir : dir + L'\\';
	return L"";
}

static void WriteLink(const std::wstring& zpr)
{
	if (gProjectDir.empty())
		return;
	wchar_t rel[MAX_PATH] = {0};
	const std::wstring from = FolderOf(zpr);
	if (!PathRelativePathToW(rel, from.c_str(), FILE_ATTRIBUTE_DIRECTORY, gProjectDir.c_str(), FILE_ATTRIBUTE_DIRECTORY))
		rel[0] = 0;
	std::wstring r = rel;
	if (r.size() > 1 && r[0] == L'.' && (r[1] == L'\\' || r[1] == L'/'))
		r = r.substr(2);
	while (!r.empty() && (r[0] == L'\\' || r[0] == L'/'))
		r = r.substr(1);
	if (FILE* f = _wfopen(LinkFor(zpr).c_str(), L"wb")) {
		fprintf(f, "Jef link\n%s\n%s\n", Utf8(r).c_str(), Utf8(gProjectDir).c_str());
		fclose(f);
		ProjectLog("project linked to", zpr);
	}
}

// ZBrush loaded (read in full) or saved a project.
static void ZprDone(const std::wstring& zpr, bool write)
{
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	gCurrentZpr = zpr;
	if (write) {
		WriteLink(zpr);
	} else {
		std::wstring dir = ReadLink(LinkFor(zpr));
		if (dir.empty())  // linked before build 266
			dir = ReadLink(zpr.substr(0, zpr.size() - 4) + L".jref");
		ProjectLog(dir.empty() ? "zbrush project opened, no Jef project:" : "zbrush project opened:", zpr);
		// A project without a link starts with no references (the first image
		// loaded makes it a Jef project, and saving links it). Builds 90-186
		// kept the references open, and another project showed the last one's
		// images. One saved before Jef watched it is reopened with Project >
		// Open Project.
		if (_wcsicmp(dir.c_str(), gProjectDir.c_str()) != 0)
			SwitchProject(dir);
	}
	LeaveCriticalSection(&gOverlayLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
}

static void TrackZprAs(HANDLE h, const std::wstring& path, bool write)
{
	if (h == INVALID_HANDLE_VALUE || !h || !IsZpr(path))
		return;
	wchar_t full[MAX_PATH] = {0};
	const std::wstring p = GetFullPathNameW(path.c_str(), MAX_PATH, full, nullptr) ? std::wstring(full) : path;
	EnterCriticalSection(&gZprLock);
	gZprFiles.push_back({h, p, write, 0, false});
	gZprCount = static_cast<LONG>(gZprFiles.size());
	LeaveCriticalSection(&gZprLock);
	ProjectLog(write ? "zpr opened for writing" : "zpr opened for reading", p);
}

static void TrackZpr(HANDLE h, const std::wstring& path, DWORD access, DWORD disposition)
{
	TrackZprAs(h, path, (access & (GENERIC_WRITE | FILE_WRITE_DATA)) != 0 || disposition == CREATE_ALWAYS || disposition == CREATE_NEW);
}

static HANDLE WINAPI HookCreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
	DWORD flags, HANDLE templ)
{
	const HANDLE h = gRealCreateFileW(name, access, share, sa, disposition, flags, templ);
	if (name)
		TrackZpr(h, name, access, disposition);
	return h;
}

static HANDLE WINAPI HookCreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
	DWORD flags, HANDLE templ)
{
	const HANDLE h = gRealCreateFileA(name, access, share, sa, disposition, flags, templ);
	if (name) {
		wchar_t w[MAX_PATH] = {0};
		MultiByteToWideChar(CP_ACP, 0, name, -1, w, MAX_PATH);
		TrackZpr(h, w, access, disposition);
	}
	return h;
}

// A handle is about to be closed: true (with what to do after the close in
// done and full) if it is a tracked .zpr.
static bool ZprClosing(HANDLE h, ZprFile& done, bool& full)
{
	bool found = false;
	full = false;
	EnterCriticalSection(&gZprLock);
	for (size_t i = 0; i < gZprFiles.size(); ++i)
		if (gZprFiles[i].handle == h) {
			done = gZprFiles[i];
			gZprFiles.erase(gZprFiles.begin() + i);
			gZprCount = static_cast<LONG>(gZprFiles.size());
			found = true;
			break;
		}
	LeaveCriticalSection(&gZprLock);
	if (found && !done.write) {
		// Read in full: the file position has reached its end.
		LARGE_INTEGER size = {}, pos = {}, zero = {};
		if (GetFileSizeEx(h, &size) && SetFilePointerEx(h, zero, &pos, FILE_CURRENT) && size.QuadPart > 0) {
			const LONGLONG end = std::max(pos.QuadPart, done.readEnd);
			full = end >= size.QuadPart * 9 / 10 || (done.mapped && done.readEnd == 0);
		}
		char what[128];
		snprintf(what, sizeof(what), "zpr closed after reading %lld (furthest %lld%s) of %lld bytes:", static_cast<long long>(pos.QuadPart),
			static_cast<long long>(done.readEnd), done.mapped ? ", mapped" : "", static_cast<long long>(size.QuadPart));
		ProjectLog(what, done.path);
	}
	return found;
}

static BOOL WINAPI HookCloseHandle(HANDLE h)
{
	if (gZprCount == 0)
		return gRealCloseHandle(h);
	ZprFile done;
	bool full = false;
	const bool found = ZprClosing(h, done, full);
	const BOOL result = gRealCloseHandle(h);
	if (found && (done.write || full))
		ZprDone(done.path, done.write);
	return result;
}

// A save written to a temporary file and then renamed to the .zpr.
static BOOL WINAPI HookMoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags)
{
	const BOOL ok = gRealMoveFileExW(from, to, flags);
	if (ok && to && IsZpr(to)) {
		wchar_t full[MAX_PATH] = {0};
		ProjectLog("zpr written by renaming to", to);
		ZprDone(GetFullPathNameW(to, MAX_PATH, full, nullptr) ? std::wstring(full) : std::wstring(to), true);
	}
	return ok;
}

static BOOL WINAPI HookMoveFileW(LPCWSTR from, LPCWSTR to)
{
	return HookMoveFileExW(from, to, MOVEFILE_COPY_ALLOWED);
}

// The other ways a save can put a finished file in place of the project
// (saving over the open project, rather than Save As to a new name).
static void ZprWrittenTo(const char* how, LPCWSTR to)
{
	if (!to || !IsZpr(to))
		return;
	wchar_t full[MAX_PATH] = {0};
	ProjectLog(how, to);
	ZprDone(GetFullPathNameW(to, MAX_PATH, full, nullptr) ? std::wstring(full) : std::wstring(to), true);
}

static void ZprWrittenToA(const char* how, LPCSTR to)
{
	if (!to)
		return;
	wchar_t w[MAX_PATH] = {0};
	MultiByteToWideChar(CP_ACP, 0, to, -1, w, MAX_PATH);
	ZprWrittenTo(how, w);
}

typedef BOOL(WINAPI* MoveFileExAFn)(LPCSTR, LPCSTR, DWORD);
typedef BOOL(WINAPI* MoveFileProgressWFn)(LPCWSTR, LPCWSTR, LPPROGRESS_ROUTINE, LPVOID, DWORD);
typedef BOOL(WINAPI* ReplaceFileWFn)(LPCWSTR, LPCWSTR, LPCWSTR, DWORD, LPVOID, LPVOID);
typedef BOOL(WINAPI* ReplaceFileAFn)(LPCSTR, LPCSTR, LPCSTR, DWORD, LPVOID, LPVOID);
typedef BOOL(WINAPI* CopyFileWFn)(LPCWSTR, LPCWSTR, BOOL);
typedef BOOL(WINAPI* CopyFileExWFn)(LPCWSTR, LPCWSTR, LPPROGRESS_ROUTINE, LPVOID, LPBOOL, DWORD);
typedef BOOL(WINAPI* SetFileInfoFn)(HANDLE, FILE_INFO_BY_HANDLE_CLASS, LPVOID, DWORD);
static MoveFileExAFn gRealMoveFileExA = nullptr;
static MoveFileProgressWFn gRealMoveFileProgressW = nullptr;
static ReplaceFileWFn gRealReplaceFileW = nullptr;
static ReplaceFileAFn gRealReplaceFileA = nullptr;
static CopyFileWFn gRealCopyFileW = nullptr;
static CopyFileExWFn gRealCopyFileExW = nullptr;
static SetFileInfoFn gRealSetFileInfo = nullptr;

static BOOL WINAPI HookMoveFileExA(LPCSTR from, LPCSTR to, DWORD flags)
{
	const BOOL ok = gRealMoveFileExA(from, to, flags);
	if (ok)
		ZprWrittenToA("zpr written by renaming (A) to", to);
	return ok;
}

static BOOL WINAPI HookMoveFileA(LPCSTR from, LPCSTR to)
{
	return HookMoveFileExA(from, to, MOVEFILE_COPY_ALLOWED);
}

static BOOL WINAPI HookMoveFileProgressW(LPCWSTR from, LPCWSTR to, LPPROGRESS_ROUTINE progress, LPVOID data, DWORD flags)
{
	const BOOL ok = gRealMoveFileProgressW(from, to, progress, data, flags);
	if (ok)
		ZprWrittenTo("zpr written by moving to", to);
	return ok;
}

static BOOL WINAPI HookReplaceFileW(LPCWSTR replaced, LPCWSTR replacement, LPCWSTR backup, DWORD flags, LPVOID ex, LPVOID res)
{
	const BOOL ok = gRealReplaceFileW(replaced, replacement, backup, flags, ex, res);
	if (ok)
		ZprWrittenTo("zpr written by replacing", replaced);
	return ok;
}

static BOOL WINAPI HookReplaceFileA(LPCSTR replaced, LPCSTR replacement, LPCSTR backup, DWORD flags, LPVOID ex, LPVOID res)
{
	const BOOL ok = gRealReplaceFileA(replaced, replacement, backup, flags, ex, res);
	if (ok)
		ZprWrittenToA("zpr written by replacing (A)", replaced);
	return ok;
}

static BOOL WINAPI HookCopyFileW(LPCWSTR from, LPCWSTR to, BOOL failIfExists)
{
	const BOOL ok = gRealCopyFileW(from, to, failIfExists);
	if (ok)
		ZprWrittenTo("zpr written by copying to", to);
	return ok;
}

static BOOL WINAPI HookCopyFileExW(LPCWSTR from, LPCWSTR to, LPPROGRESS_ROUTINE progress, LPVOID data, LPBOOL cancel, DWORD flags)
{
	const BOOL ok = gRealCopyFileExW(from, to, progress, data, cancel, flags);
	if (ok)
		ZprWrittenTo("zpr written by copying (ex) to", to);
	return ok;
}

// A rename through the file's handle (FileRenameInfo, FileRenameInfoEx).
static BOOL WINAPI HookSetFileInfo(HANDLE h, FILE_INFO_BY_HANDLE_CLASS cls, LPVOID info, DWORD size)
{
	const BOOL ok = gRealSetFileInfo(h, cls, info, size);
	if (ok && info && (cls == FileRenameInfo || static_cast<int>(cls) == 22) && size >= sizeof(FILE_RENAME_INFO)) {
		const FILE_RENAME_INFO* r = static_cast<const FILE_RENAME_INFO*>(info);
		const std::wstring to(r->FileName, r->FileNameLength / sizeof(wchar_t));
		ZprWrittenTo("zpr written by renaming its handle to", to.c_str());
	}
	return ok;
}

// ---------------------------------------------------------------------------
// The same, one level down: ntdll's NtCreateFile, NtOpenFile, NtReadFile,
// NtCreateSection, NtSetInformationFile and NtClose, which every way of
// opening, reading, renaming and closing a file ends in (whichever module or
// runtime ZBrush uses). Each is a system call stub, "mov r10, rcx; mov eax,
// n" (8 bytes) then the call; its first 5 bytes become a jump to the hook (by
// way of a relay page near ntdll), and the hook calls the stub through a copy
// of those 8 bytes that jumps back to the rest.
// ---------------------------------------------------------------------------
typedef NTSTATUS(NTAPI* NtCreateFileFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG,
	ULONG, ULONG, PVOID, ULONG);
typedef NTSTATUS(NTAPI* NtOpenFileFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG);
typedef NTSTATUS(NTAPI* NtReadFileFn)(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);
typedef NTSTATUS(NTAPI* NtCreateSectionFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PLARGE_INTEGER, ULONG, ULONG, HANDLE);
typedef NTSTATUS(NTAPI* NtSetInformationFileFn)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
typedef NTSTATUS(NTAPI* NtCloseFn)(HANDLE);
static NtCreateFileFn gNtCreateFile = nullptr;
static NtOpenFileFn gNtOpenFile = nullptr;
static NtReadFileFn gNtReadFile = nullptr;
static NtCreateSectionFn gNtCreateSection = nullptr;
static NtSetInformationFileFn gNtSetInformationFile = nullptr;
static NtCloseFn gNtClose = nullptr;

// The file a call names: "\??\C:\..." as a Win32 path, joined to its root
// directory if it has one. Empty unless it is a .zpr.
static std::wstring NtZprPath(POBJECT_ATTRIBUTES attr)
{
	if (!attr || !attr->ObjectName || !attr->ObjectName->Buffer)
		return L"";
	std::wstring name(attr->ObjectName->Buffer, attr->ObjectName->Length / sizeof(wchar_t));
	if (!IsZpr(name))
		return L"";
	if (name.compare(0, 8, L"\\??\\UNC\\") == 0)
		name = L"\\\\" + name.substr(8);
	else if (name.compare(0, 4, L"\\??\\") == 0 || name.compare(0, 4, L"\\\\?\\") == 0)
		name = name.substr(4);
	if (attr->RootDirectory) {
		wchar_t root[MAX_PATH] = {0};
		const DWORD n = GetFinalPathNameByHandleW(attr->RootDirectory, root, MAX_PATH, FILE_NAME_NORMALIZED);
		if (n && n < MAX_PATH) {
			std::wstring r = root;
			if (r.compare(0, 4, L"\\\\?\\") == 0)
				r = r.substr(4);
			if (!r.empty() && r.back() != L'\\')
				r += L'\\';
			name = r + name;
		}
	}
	return name;
}

static bool NtWrites(ACCESS_MASK access, ULONG disposition)
{
	// FILE_SUPERSEDE 0, FILE_CREATE 2, FILE_OVERWRITE 4, FILE_OVERWRITE_IF 5.
	return (access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0 || disposition == 0 || disposition == 2 ||
		disposition == 4 || disposition == 5;
}

static NTSTATUS NTAPI HookNtCreateFile(PHANDLE h, ACCESS_MASK access, POBJECT_ATTRIBUTES attr, PIO_STATUS_BLOCK io,
	PLARGE_INTEGER alloc, ULONG attrs, ULONG share, ULONG disposition, ULONG options, PVOID ea, ULONG eaLen)
{
	const NTSTATUS st = gNtCreateFile(h, access, attr, io, alloc, attrs, share, disposition, options, ea, eaLen);
	if (st >= 0 && h) {
		const std::wstring path = NtZprPath(attr);
		if (!path.empty())
			TrackZprAs(*h, path, NtWrites(access, disposition));
	}
	return st;
}

static NTSTATUS NTAPI HookNtOpenFile(PHANDLE h, ACCESS_MASK access, POBJECT_ATTRIBUTES attr, PIO_STATUS_BLOCK io, ULONG share,
	ULONG options)
{
	const NTSTATUS st = gNtOpenFile(h, access, attr, io, share, options);
	if (st >= 0 && h) {
		const std::wstring path = NtZprPath(attr);
		if (!path.empty())
			TrackZprAs(*h, path, NtWrites(access, 1));
	}
	return st;
}

static NTSTATUS NTAPI HookNtReadFile(HANDLE h, HANDLE ev, PVOID apc, PVOID ctx, PIO_STATUS_BLOCK io, PVOID buf, ULONG len,
	PLARGE_INTEGER offset, PULONG key)
{
	const NTSTATUS st = gNtReadFile(h, ev, apc, ctx, io, buf, len, offset, key);
	if (gZprCount && st >= 0 && offset && offset->QuadPart >= 0) {
		EnterCriticalSection(&gZprLock);
		for (ZprFile& z : gZprFiles)
			if (z.handle == h)
				z.readEnd = std::max(z.readEnd, offset->QuadPart + static_cast<LONGLONG>(len));
		LeaveCriticalSection(&gZprLock);
	}
	return st;
}

static NTSTATUS NTAPI HookNtCreateSection(PHANDLE section, ACCESS_MASK access, POBJECT_ATTRIBUTES attr, PLARGE_INTEGER size,
	ULONG protect, ULONG attrs, HANDLE file)
{
	const NTSTATUS st = gNtCreateSection(section, access, attr, size, protect, attrs, file);
	if (gZprCount && st >= 0 && file) {
		EnterCriticalSection(&gZprLock);
		for (ZprFile& z : gZprFiles)
			if (z.handle == file)
				z.mapped = true;
		LeaveCriticalSection(&gZprLock);
	}
	return st;
}

static NTSTATUS NTAPI HookNtSetInformationFile(HANDLE h, PIO_STATUS_BLOCK io, PVOID info, ULONG len, ULONG cls)
{
	const NTSTATUS st = gNtSetInformationFile(h, io, info, len, cls);
	// FileRenameInformation 10, FileRenameInformationEx 65; the same layout
	// as FILE_RENAME_INFO.
	if (st >= 0 && info && (cls == 10 || cls == 65) && len >= sizeof(FILE_RENAME_INFO)) {
		const FILE_RENAME_INFO* r = static_cast<const FILE_RENAME_INFO*>(info);
		UNICODE_STRING name = {static_cast<USHORT>(r->FileNameLength), static_cast<USHORT>(r->FileNameLength),
			const_cast<PWSTR>(r->FileName)};
		OBJECT_ATTRIBUTES attr = {};
		attr.Length = sizeof(attr);
		attr.RootDirectory = r->RootDirectory;
		attr.ObjectName = &name;
		const std::wstring to = NtZprPath(&attr);
		if (!to.empty())
			ZprWrittenTo("zpr written by renaming to", to.c_str());
	}
	return st;
}

static NTSTATUS NTAPI HookNtClose(HANDLE h)
{
	if (gZprCount == 0)
		return gNtClose(h);
	ZprFile done;
	bool full = false;
	const bool found = ZprClosing(h, done, full);
	const NTSTATUS st = gNtClose(h);
	if (found && (done.write || full))
		ZprDone(done.path, done.write);
	return st;
}

// A page within 2 GB of ntdll, for the relays and the copied stub starts.
static BYTE* NearPage(BYTE* target)
{
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	const ULONG_PTR gran = si.dwAllocationGranularity;
	ULONG_PTR base = reinterpret_cast<ULONG_PTR>(target) & ~(gran - 1);
	for (ULONG_PTR d = gran; d < 0x70000000ull; d += gran) {
		for (int sign = -1; sign <= 1; sign += 2) {
			const ULONG_PTR at = sign < 0 ? base - d : base + d;
			if (sign < 0 && d > base)
				continue;
			if (void* p = VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
				return static_cast<BYTE*>(p);
		}
	}
	return nullptr;
}

static void PutJump(BYTE* at, const void* to)
{
	// jmp [rip+0]; dq to
	at[0] = 0xFF;
	at[1] = 0x25;
	memset(at + 2, 0, 4);
	memcpy(at + 6, &to, 8);
}

// Hooks ntdll's stub name with hook; real gets a way to call the stub.
// False (nothing changed) if the stub does not start as expected.
static bool HookStub(HMODULE ntdll, const char* name, const void* hook, void** real, BYTE*& page)
{
	BYTE* fn = reinterpret_cast<BYTE*>(GetProcAddress(ntdll, name));
	if (!fn || !page)
		return false;
	if (!(fn[0] == 0x4C && fn[1] == 0x8B && fn[2] == 0xD1 && fn[3] == 0xB8))
		return false;
	BYTE* copy = page;    // the first 8 bytes, then a jump to the rest
	BYTE* relay = page + 32;  // the jump to the hook
	const LONGLONG rel = relay - (fn + 5);
	if (rel > 0x7FFFFFFFll || rel < -0x80000000ll)
		return false;
	memcpy(copy, fn, 8);
	PutJump(copy + 8, fn + 8);
	PutJump(relay, hook);
	DWORD old;
	if (!VirtualProtect(fn, 8, PAGE_EXECUTE_READWRITE, &old))
		return false;
	*real = copy;
	BYTE jmp[5] = {0xE9};
	const int32_t r32 = static_cast<int32_t>(rel);
	memcpy(jmp + 1, &r32, 4);
	memcpy(fn, jmp, 5);
	VirtualProtect(fn, 8, old, &old);
	FlushInstructionCache(GetCurrentProcess(), fn, 8);
	page += 64;
	return true;
}

// Installs all six or none (any stub not as expected); true if installed.
static bool InstallNtHooks()
{
	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	if (!ntdll)
		return false;
	const char* names[6] = {"NtCreateFile", "NtOpenFile", "NtReadFile", "NtCreateSection", "NtSetInformationFile", "NtClose"};
	for (const char* n : names) {
		const BYTE* fn = reinterpret_cast<const BYTE*>(GetProcAddress(ntdll, n));
		if (!fn || !(fn[0] == 0x4C && fn[1] == 0x8B && fn[2] == 0xD1 && fn[3] == 0xB8)) {
			ProjectLog("ntdll stub not as expected, watching imports instead:", Widen(n));
			return false;
		}
	}
	BYTE* page = NearPage(reinterpret_cast<BYTE*>(GetProcAddress(ntdll, "NtClose")));
	if (!page)
		return false;
	// NtClose last: the others must be in place before closes are watched.
	bool ok = HookStub(ntdll, "NtCreateFile", reinterpret_cast<const void*>(&HookNtCreateFile), reinterpret_cast<void**>(&gNtCreateFile), page);
	ok = ok && HookStub(ntdll, "NtOpenFile", reinterpret_cast<const void*>(&HookNtOpenFile), reinterpret_cast<void**>(&gNtOpenFile), page);
	ok = ok && HookStub(ntdll, "NtReadFile", reinterpret_cast<const void*>(&HookNtReadFile), reinterpret_cast<void**>(&gNtReadFile), page);
	ok = ok && HookStub(ntdll, "NtCreateSection", reinterpret_cast<const void*>(&HookNtCreateSection),
		reinterpret_cast<void**>(&gNtCreateSection), page);
	ok = ok && HookStub(ntdll, "NtSetInformationFile", reinterpret_cast<const void*>(&HookNtSetInformationFile),
		reinterpret_cast<void**>(&gNtSetInformationFile), page);
	ok = ok && HookStub(ntdll, "NtClose", reinterpret_cast<const void*>(&HookNtClose), reinterpret_cast<void**>(&gNtClose), page);
	return ok;
}

// Points every module's imports of CreateFileW/A and CloseHandle (from
// kernel32 or kernelbase) at the hooks, except system modules other than
// the C runtimes ZBrush may read files through.
static void PatchImports(HMODULE module, const void* const* from, const void* const* to, int count)
{
	BYTE* base = reinterpret_cast<BYTE*>(module);
	const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		return;
	const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
	const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir.VirtualAddress || !dir.Size)
		return;
	for (const IMAGE_IMPORT_DESCRIPTOR* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
		for (IMAGE_THUNK_DATA* t = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk); t->u1.Function; ++t) {
			for (int i = 0; i < count; ++i) {
				if (!from[i] || reinterpret_cast<const void*>(t->u1.Function) != from[i])
					continue;
				DWORD old;
				if (VirtualProtect(&t->u1.Function, sizeof(t->u1.Function), PAGE_READWRITE, &old)) {
					t->u1.Function = reinterpret_cast<ULONG_PTR>(to[i]);
					VirtualProtect(&t->u1.Function, sizeof(t->u1.Function), old, &old);
				}
			}
		}
	}
}

static void InstallZprHooks()
{
	if (gZprReady)
		return;
	gZprReady = true;
	InitializeCriticalSection(&gZprLock);
	// Only the first Jef DLL in ZBrush watches its files (the name stays
	// JRef's, so a JRef DLL from before build 266 counts): a second one (the
	// installed copy and this folder's both loaded, as when an update
	// installs a copy ZBrush is still about to load) would hook the hooks and
	// see every save twice. The mutex lives as long as ZBrush.
	wchar_t name[64];
	swprintf(name, 64, L"Local\\JRefFileHooks-%lu", GetCurrentProcessId());
	CreateMutexW(nullptr, FALSE, name);
	if (GetLastError() == ERROR_ALREADY_EXISTS) {
		ProjectLog("another Jef DLL already watches ZBrush's project files; this one does not:", DllFolder());
		return;
	}
	HMODULE k32 = GetModuleHandleW(L"kernel32.dll"), kb = GetModuleHandleW(L"kernelbase.dll");
	gRealCreateFileW = reinterpret_cast<CreateFileWFn>(GetProcAddress(k32, "CreateFileW"));
	gRealCreateFileA = reinterpret_cast<CreateFileAFn>(GetProcAddress(k32, "CreateFileA"));
	gRealCloseHandle = reinterpret_cast<CloseHandleFn>(GetProcAddress(k32, "CloseHandle"));
	gRealMoveFileExW = reinterpret_cast<MoveFileExWFn>(GetProcAddress(k32, "MoveFileExW"));
	if (!gRealCreateFileW || !gRealCreateFileA || !gRealCloseHandle || !gRealMoveFileExW)
		return;
	if (InstallNtHooks()) {
		HWND zb = nullptr;
		EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&zb));
		wchar_t title[512] = {0};
		if (zb)
			GetWindowTextW(zb, title, 512);
		ProjectLog("watching ZBrush's project files (ntdll), window:", title);
		return;
	}
	gRealMoveFileExA = reinterpret_cast<MoveFileExAFn>(GetProcAddress(k32, "MoveFileExA"));
	gRealMoveFileProgressW = reinterpret_cast<MoveFileProgressWFn>(GetProcAddress(k32, "MoveFileWithProgressW"));
	gRealReplaceFileW = reinterpret_cast<ReplaceFileWFn>(GetProcAddress(k32, "ReplaceFileW"));
	gRealReplaceFileA = reinterpret_cast<ReplaceFileAFn>(GetProcAddress(k32, "ReplaceFileA"));
	gRealCopyFileW = reinterpret_cast<CopyFileWFn>(GetProcAddress(k32, "CopyFileW"));
	gRealCopyFileExW = reinterpret_cast<CopyFileExWFn>(GetProcAddress(k32, "CopyFileExW"));
	gRealSetFileInfo = reinterpret_cast<SetFileInfoFn>(GetProcAddress(k32, "SetFileInformationByHandle"));
	auto at = [](HMODULE m, const char* name) { return m ? reinterpret_cast<const void*>(GetProcAddress(m, name)) : nullptr; };
	// Each function as kernel32 and kernelbase export it, and its hook (one
	// whose real function is missing is left alone).
	const struct { const char* name; const void* hook; bool real; } hooks[] = {
		{"CreateFileW", reinterpret_cast<const void*>(&HookCreateFileW), true},
		{"CreateFileA", reinterpret_cast<const void*>(&HookCreateFileA), true},
		{"CloseHandle", reinterpret_cast<const void*>(&HookCloseHandle), true},
		{"MoveFileExW", reinterpret_cast<const void*>(&HookMoveFileExW), true},
		{"MoveFileW", reinterpret_cast<const void*>(&HookMoveFileW), true},
		{"MoveFileExA", reinterpret_cast<const void*>(&HookMoveFileExA), gRealMoveFileExA != nullptr},
		{"MoveFileA", reinterpret_cast<const void*>(&HookMoveFileA), gRealMoveFileExA != nullptr},
		{"MoveFileWithProgressW", reinterpret_cast<const void*>(&HookMoveFileProgressW), gRealMoveFileProgressW != nullptr},
		{"ReplaceFileW", reinterpret_cast<const void*>(&HookReplaceFileW), gRealReplaceFileW != nullptr},
		{"ReplaceFileA", reinterpret_cast<const void*>(&HookReplaceFileA), gRealReplaceFileA != nullptr},
		{"CopyFileW", reinterpret_cast<const void*>(&HookCopyFileW), gRealCopyFileW != nullptr},
		{"CopyFileExW", reinterpret_cast<const void*>(&HookCopyFileExW), gRealCopyFileExW != nullptr},
		{"SetFileInformationByHandle", reinterpret_cast<const void*>(&HookSetFileInfo), gRealSetFileInfo != nullptr},
	};
	const void* from[32] = {nullptr};
	const void* to[32] = {nullptr};
	int count = 0;
	for (const auto& h : hooks) {
		if (!h.real)
			continue;
		from[count] = at(k32, h.name);
		to[count++] = h.hook;
		from[count] = at(kb, h.name);
		to[count++] = h.hook;
	}
	wchar_t sys[MAX_PATH] = {0};
	GetWindowsDirectoryW(sys, MAX_PATH);
	const size_t sysLen = wcslen(sys);
	HMODULE self = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(&InstallZprHooks), &self);
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
	if (snap == INVALID_HANDLE_VALUE)
		return;
	MODULEENTRY32W me = {sizeof(me)};
	int patched = 0;
	for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
		if (me.hModule == self)
			continue;
		const bool system = sysLen && _wcsnicmp(me.szExePath, sys, sysLen) == 0;
		const bool runtime = _wcsicmp(me.szModule, L"ucrtbase.dll") == 0 || _wcsicmp(me.szModule, L"msvcrt.dll") == 0 ||
			_wcsnicmp(me.szModule, L"msvcp", 5) == 0;
		if (system && !runtime)
			continue;
		PatchImports(me.hModule, from, to, count);
		++patched;
	}
	CloseHandle(snap);
	char what[64];
	snprintf(what, sizeof(what), "watching ZBrush's project files (%d modules), window:", patched);
	HWND zb = nullptr;
	EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&zb));
	wchar_t title[512] = {0};
	if (zb)
		GetWindowTextW(zb, title, 512);
	ProjectLog(what, title);
}

// text: "open path", path being a project's project.jref (or any file in its
// folder, or a ZBrush project's .jref link): makes it the project. "has"
// returns 1 if a project is open. Returns 1, or -1 if the folder does not
// exist.
ZFUNC RSProject(char* text, double, char*, int, char*, int, char**)
{
	if (!text)
		return -1;
	EnsureLock();
	InstallZprHooks();
	if (strncmp(text, "has", 3) == 0) {
		ProjectFolder();
		return gProjectDir.empty() ? 0 : 1;
	}
	if (strncmp(text, "open ", 5) != 0)
		return -1;
	std::wstring path = Widen(text + 5);
	if (path.size() > 2 && path[0] == L'!' && path[1] == L':')
		path = path.substr(2);
	for (wchar_t& c : path)
		if (c == L'/')
			c = L'\\';
	const DWORD attr = GetFileAttributesW(path.c_str());
	if (attr == INVALID_FILE_ATTRIBUTES)
		return -1;
	if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
		const std::wstring linked = ReadLink(path);
		const size_t slash = path.find_last_of(L'\\');
		path = !linked.empty() ? linked : slash == std::wstring::npos ? L"" : path.substr(0, slash);
	}
	if (path.empty())
		return -1;
	if (path.back() != L'\\')
		path += L'\\';
	EnterCriticalSection(&gOverlayLock);
	SwitchProject(path);
	LeaveCriticalSection(&gOverlayLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	return 1;
}

// text: "name" returns a stored number (0 if none), "name value" stores it.
// Kept in values.txt next to the DLL (this computer's settings: the saved
// document background, the depth fix).
ZFUNC RSValue(char* text, double, char*, int, char*, int, char**)
{
	char name[32] = {0};
	double value = 0;
	if (!text)
		return 0;
	const int n = sscanf(text, "%31s %lf", name, &value);
	if (n < 1)
		return 0;
	std::vector<std::pair<std::string, double>> values;
	const std::wstring path = DataFolder() + L"values.txt";
	if (FILE* f = _wfopen(path.c_str(), L"rb")) {
		char k[32];
		double v;
		while (fscanf(f, "%31s %lf", k, &v) == 2)
			values.push_back({k, v});
		fclose(f);
	}
	double found = 0;
	bool had = false;
	for (auto& kv : values)
		if (kv.first == name) {
			if (n == 2)
				kv.second = value;
			found = kv.second;
			had = true;
		}
	if (n == 2) {
		if (!had)
			values.push_back({name, value});
		if (FILE* f = _wfopen(path.c_str(), L"wb")) {
			for (const auto& kv : values)
				fprintf(f, "%s %.6f\n", kv.first.c_str(), kv.second);
			fclose(f);
		}
		return static_cast<float>(value);
	}
	return static_cast<float>(found);
}

// text: the image's full path, for the slot given to RSViewPrep. The view
// is anchored at the current zoom and position and shown, fitted to the
// document. Returns 1 (shown), 2 (kept: not snapped to that view now), -1 if
// the image cannot be read, -2 without RSViewPrep.
ZFUNC RSViewImage(char* text, double, char*, int, char*, int, char**)
{
	if (gPrepSlot < 0)
		return -2;
	if (!text)
		return -1;
	{
		StartGdiplus();
		Gdiplus::Bitmap image(Widen(text).c_str());
		if (image.GetLastStatus() != Gdiplus::Ok || image.GetWidth() == 0)
			return -1;
	}
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	LoadViews();
	View& w = gViews[gPrepSlot];
	w.path = ProjectImage(gPrepSlot, text);
	if (!gCurrentZpr.empty())
		WriteLink(gCurrentZpr);
	w.imgSX = w.imgSY = 1;
	w.imgX = w.imgY = w.imgRot = 0;
	// Shown (and the model's outline recorded) now only when snapped to that
	// view; otherwise kept until it is snapped to.
	const std::vector<int> codes = CurrentRotCodes();
	const bool here = gNativeOk && AtView(codes, gPrepSlot);
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu image for slot %d: rotation read %d, snapped codes", GetTickCount(), gPrepSlot, gNativeOk ? 1 : 0);
		for (int c : codes)
			fprintf(f, " %d", c);
		fprintf(f, " (slot's code %d): %s\n", gPrepSlot < 6 ? kViewCodes[gPrepSlot] : -1, here ? "shown now" : "kept for later");
		fclose(f);
	}
	float result = 1;
	if (here) {
		AnchorSlot(gPrepSlot, gPrep);
	} else {
		w.used = true;
		w.scale = gPrep[0];
		w.ax = gPrep[1];
		w.ay = gPrep[2];
		w.mask.clear();
		w.gw = 0;
		SaveMask(gPrepSlot);
		SaveViews();
		ViewLog("image stored for later", gPrepSlot);
		result = 2;
	}
	gPrepSlot = -1;
	LeaveCriticalSection(&gOverlayLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	WaitViewRecord();
	return result;
}

// text: "slot scale x y rx ry rz": Anchor pressed while a view is showing.
// Returns 1, or -1.
ZFUNC RSViewAnchor(char* text, double, char*, int, char*, int, char**)
{
	int slot;
	double v[6];
	if (!text || sscanf(text, "%d %lf %lf %lf %lf %lf %lf", &slot, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 7 ||
			slot < 0 || slot >= kViewSlots || v[0] <= 0)
		return -1;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	LoadViews();
	AnchorSlot(slot, v);
	LeaveCriticalSection(&gOverlayLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	WaitViewRecord();
	return 1;
}

// text: "slot". Removes a view's image. If it was showing, the background
// goes black until another view is snapped to. Returns 1.
ZFUNC RSViewClear(char* text, double, char*, int, char*, int, char**)
{
	const int slot = text ? atoi(text) : -1;
	if (slot < 0 || slot >= kDefaultView)
		return -1;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	LoadViews();
	gViews[slot] = View();
	SaveMask(slot);
	SaveViews();
	ViewLog("image removed", slot);
	if (gActiveView == slot)
		BlankView();
	LeaveCriticalSection(&gOverlayLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	return 1;
}

// text: "slot". 1 if the view has an image, else 0.
ZFUNC RSViewUsed(char* text, double, char*, int, char*, int, char**)
{
	const int slot = text ? atoi(text) : -1;
	if (slot < 0 || slot >= kViewSlots)
		return 0;
	LoadViews();
	return gViews[slot].used ? 1 : 0;
}

// text: "slot field", field 0-5: scale, x, y, rx, ry, rz of its anchor.
ZFUNC RSViewGet(char* text, double, char*, int, char*, int, char**)
{
	int slot = -1, field = -1;
	if (!text || sscanf(text, "%d %d", &slot, &field) != 2 || slot < 0 || slot >= kViewSlots || field < 0 || field > 5)
		return 0;
	LoadViews();
	const View& v = gViews[slot];
	const double f[6] = {v.scale, v.ax, v.ay, v.rx, v.ry, v.rz};
	return static_cast<float>(f[field]);
}

// Hides the overlay. Returns 1.
// ---------------------------------------------------------------------------
// Status: a small message box over ZBrush's window, shown from pressing
// Overlay until it is done. A ZBrush note only stays up while the script
// waits on it, and the script is busy in the DLL for most of the press, so
// the box is the DLL's own window, on its own thread (ZBrush does not pump
// messages while a script runs). It is click-through and left out of screen
// captures, so the canvas search and the overlay never see it.
// ---------------------------------------------------------------------------
static SRWLOCK gStatusLock = SRWLOCK_INIT;
static std::wstring gStatusText;
static HWND gStatusWnd = nullptr;
static const UINT WM_RS_STATUS = WM_APP + 41;

static void PlaceStatus(HWND wnd)
{
	AcquireSRWLockShared(&gStatusLock);
	const std::wstring text = gStatusText;
	ReleaseSRWLockShared(&gStatusLock);
	if (text.empty()) {
		ShowWindow(wnd, SW_HIDE);
		return;
	}
	HDC dc = GetDC(wnd);
	HFONT font = static_cast<HFONT>(GetPropW(wnd, L"font"));
	HGDIOBJ old = SelectObject(dc, font);
	RECT tr = {0, 0, 900, 0};
	DrawTextW(dc, text.c_str(), -1, &tr, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
	SelectObject(dc, old);
	ReleaseDC(wnd, dc);
	const int w = tr.right + 48, h = tr.bottom + 28;
	HWND zb = nullptr;
	EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&zb));
	RECT zr;
	if (!zb || !GetWindowRect(zb, &zr))
		SystemParametersInfoW(SPI_GETWORKAREA, 0, &zr, 0);
	const int x = (zr.left + zr.right - w) / 2, y = zr.top + (zr.bottom - zr.top) / 5;
	SetWindowPos(wnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
	InvalidateRect(wnd, nullptr, TRUE);
}

static LRESULT CALLBACK StatusProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_RS_STATUS:
		// wp 1: a short notice, gone by itself after 3.5 s.
		KillTimer(wnd, 1);
		if (wp)
			SetTimer(wnd, 1, 3500, nullptr);
		PlaceStatus(wnd);
		return 0;
	case WM_TIMER:
		KillTimer(wnd, 1);
		AcquireSRWLockExclusive(&gStatusLock);
		gStatusText.clear();
		ReleaseSRWLockExclusive(&gStatusLock);
		PlaceStatus(wnd);
		return 0;
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(wnd, &ps);
		RECT r;
		GetClientRect(wnd, &r);
		HBRUSH bg = CreateSolidBrush(RGB(36, 36, 36)), bar = CreateSolidBrush(RGB(232, 128, 32));
		FillRect(dc, &r, bg);
		RECT b = {0, 0, 5, r.bottom};
		FillRect(dc, &b, bar);
		DeleteObject(bg);
		DeleteObject(bar);
		AcquireSRWLockShared(&gStatusLock);
		const std::wstring text = gStatusText;
		ReleaseSRWLockShared(&gStatusLock);
		HGDIOBJ old = SelectObject(dc, static_cast<HFONT>(GetPropW(wnd, L"font")));
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, RGB(235, 235, 235));
		RECT tr = {24, 14, r.right - 24, r.bottom - 14};
		DrawTextW(dc, text.c_str(), -1, &tr, DT_WORDBREAK | DT_NOPREFIX);
		SelectObject(dc, old);
		EndPaint(wnd, &ps);
		return 0;
	}
	case WM_NCHITTEST:
		return HTTRANSPARENT;
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

static DWORD WINAPI StatusThread(LPVOID ready)
{
	WNDCLASSW wc = {};
	wc.lpfnWndProc = StatusProc;
	wc.hInstance = GetModuleHandleW(nullptr);
	wc.lpszClassName = L"JRefStatus";
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	RegisterClassW(&wc);
	HWND wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED, L"JRefStatus",
		L"Jef", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr);
	if (wnd) {
		SetLayeredWindowAttributes(wnd, 0, 240, LWA_ALPHA);
		SetWindowDisplayAffinity(wnd, 0x11);  // WDA_EXCLUDEFROMCAPTURE
		HFONT font = CreateFontW(-20, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
		SetPropW(wnd, L"font", font);
	}
	gStatusWnd = wnd;
	SetEvent(static_cast<HANDLE>(ready));
	if (!wnd)
		return 0;
	MSG m;
	while (GetMessageW(&m, nullptr, 0, 0) > 0) {
		TranslateMessage(&m);
		DispatchMessageW(&m);
	}
	return 0;
}

// text: the message to show over ZBrush ("\n" for a new line), or empty to
// hide it. Starting with "~", a short notice that goes by itself (the
// plugin shows no popups). Returns 1, or 0 if the box could not be made.
ZFUNC RSStatus(char* text, double, char*, int, char*, int, char**)
{
	std::string t = text ? text : "";
	const bool brief = !t.empty() && t[0] == '~';
	if (brief)
		t.erase(0, 1);
	if (FILE* f = brief ? _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab") : nullptr) {
		fprintf(f, "%lu notice: %s\n", GetTickCount(), t.c_str());
		fclose(f);
	}
	AcquireSRWLockExclusive(&gStatusLock);
	gStatusText = Widen(t.c_str());
	ReleaseSRWLockExclusive(&gStatusLock);
	if (!gStatusWnd) {
		if (t.empty())
			return 1;
		HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		HANDLE th = CreateThread(nullptr, 0, StatusThread, ready, 0, nullptr);
		if (th) {
			WaitForSingleObject(ready, 2000);
			CloseHandle(th);
		}
		CloseHandle(ready);
		if (!gStatusWnd)
			return 0;
	}
	PostMessageW(gStatusWnd, WM_RS_STATUS, brief ? 1 : 0, 0);
	return 1;
}

ZFUNC RSOverlayStop(char*, double, char*, int, char*, int, char**)
{
	if (gOverlayWnd) {
		EnterCriticalSection(&gOverlayLock);
		gOverlay.visible = false;
		gViewAway = true;
		gViewJob = 0;
		gAdjust = false;
		gAdjustDrag = 0;
		LeaveCriticalSection(&gOverlayLock);
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	}
	return 1;
}

// text: a switch of the plugin's: "overlay", "overlayoff", "classic",
// "pureref", "left", "multi", "auto3d", "adjust", or "a N" / "b N" (view N in the
// upper / lower Multiview image). Returns 1 if it is on, else 0: each switch
// starts as this, and ZBrush loads the plugin again for every press.
// text "1" or "0": ZBrush's Persp wanted on or off (Auto Persp, when no Persp
// button is found for ZScript to set). Persp is read from ZBrush's projection
// record; if it is not as wanted, ZBrush's Persp key (P) is pressed, which
// ZBrush handles once the script returns. Returns 1 if pressed, 0 if already
// so, -1 if Persp cannot be read or ZBrush is not in front. Logged.
ZFUNC RSPersp(char* text, double, char*, int, char*, int, char**)
{
	const bool want = text && atoi(text) != 0;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	const double docW = gOverlay.docW, docH = gOverlay.docH;
	LeaveCriticalSection(&gOverlayLock);
	bool persp = false;
	double eye = 0;
	float result = -1;
	if (ProjRead(docW, docH, persp, eye) && ZBrushInFront()) {
		result = 0;
		if (persp != want) {
			INPUT in[2] = {};
			in[0].type = in[1].type = INPUT_KEYBOARD;
			in[0].ki.wVk = in[1].ki.wVk = 'P';
			in[1].ki.dwFlags = KEYEVENTF_KEYUP;
			result = SendInput(2, in, sizeof(INPUT)) == 2 ? 1.0f : -1.0f;
		}
	}
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu auto persp: no Persp button; Persp wanted %s, is %s: %s\n", GetTickCount(), want ? "on" : "off", persp ? "on" : "off",
			result == 1 ? "pressed P" : result == 0 ? "already so" : "could not read Persp or press P");
		fclose(f);
	}
	return result;
}

// Lays ZBrush's menu bar out again once a session, after the script has made
// the JEF menu: IPalette puts it in the bar's alphabetical order but ZBrush
// draws it at the end until the bar is next laid out. 1 if done.
ZFUNC RSMenuBar(char*, double, char*, int, char*, int, char**)
{
	static bool done = false;
	if (done)
		return 1;
	// Only the menu bar and its routine are needed, not the rest Resolve checks.
	zbn::Resolve();
	done = zbn::LayoutMenuBar();
	ProjectLog(done ? "menu bar laid out" : ("menu bar not laid out (ZBrush " + zbn::S().version + "):" + zbn::S().notes).c_str(), L"");
	return done ? 1.0f : 0.0f;
}

ZFUNC RSIsOn(char* text, double, char*, int, char*, int, char**)
{
	char name[16] = {0};
	int n = -1;
	if (!text || sscanf(text, "%15s %d", name, &n) < 1)
		return 0;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	LoadDisplay();
	const bool visible = gOverlay.visible;
	bool on = false;
	if (strcmp(name, "overlay") == 0) on = visible;
	else if (strcmp(name, "overlayoff") == 0) on = !visible;
	else if (strcmp(name, "classic") == 0) on = gMode == 0;
	else if (strcmp(name, "pureref") == 0) on = gMode == 1;
	else if (strcmp(name, "left") == 0) on = gPanelLeft != 0;
	else if (strcmp(name, "multi") == 0) on = gMulti != 0;
	else if (strcmp(name, "auto3d") == 0) on = gAuto3D != 0;
	else if (strcmp(name, "symmetry") == 0) on = gSymmetry != 0;
	else if (strcmp(name, "autopersp") == 0) on = gAutoPersp != 0;
	else if (strcmp(name, "perspwanted") == 0) on = gPerspFor[gMode == 1];
	else if (strcmp(name, "adjust") == 0) on = gAdjust;
	else if (strcmp(name, "a") == 0) on = gMultiA == n;
	else if (strcmp(name, "b") == 0) on = gMultiB == n;
	LeaveCriticalSection(&gOverlayLock);
	return on ? 1.0f : 0.0f;
}

// Copies Jef into ZBrush's ZStartup\ZPlugs64 folder (Jef.zsc there as
// ZZ_Jef.zsc, the DLL and icon in Jef_Data next to it), so loading Jef.txt once with
// ZScript > Load installs it. Returns 1 if installed, 2 if installed over
// another build (an update: ZBrush then runs the installed copy, which makes
// the buttons), 0 if this already is the installed copy, -1 if it could not
// be written (no permission), -2 if ZBrush has no ZPlugs64 folder, -3 if
// Jef.zsc is not next to Jef_Data.
ZFUNC RSInstall(char*, double, char*, int, char*, int, char**)
{
	wchar_t exe[MAX_PATH] = {0};
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	const std::wstring plugs = FolderOf(exe) + L"ZStartup\\ZPlugs64\\";
	if (!IsFolder(plugs))
		return -2;
	const std::wstring own = DllFolder();  // the Jef_Data folder
	const std::wstring parent = FolderOf(own.substr(0, own.size() - 1));  // where Jef.zsc is
	// The install from before the rename to Jef (build 266): its plugin
	// would load as well. Its settings move into this one's folder once
	// ZBrush no longer loads its DLL (the next start).
	DeleteFileW((plugs + L"ZZ_JRef.zsc").c_str());
	DeleteFileW((plugs + L"JRef.zsc").c_str());
	if (_wcsicmp(parent.c_str(), plugs.c_str()) == 0) {
		static bool moved = false;
		if (!moved && IsFolder(plugs + L"JRef_Data\\") && !GetModuleHandleW(L"JRef64.dll"))
			MoveOldData(plugs + L"JRef_Data\\", own);
		moved = true;
		return 0;
	}
	// Once a session, the same answer after: the top level (and this) runs
	// on every press.
	static int done = 0;
	if (done)
		return static_cast<float>(done == 1 ? 0 : done);
	const std::wstring zsc = parent + L"Jef.zsc";
	if (GetFileAttributesW(zsc.c_str()) == INVALID_FILE_ATTRIBUTES)
		return -3;
	// An installed copy that differs from this one is an older build.
	auto readAll = [](const std::wstring& path, std::string& out) {
		FILE* f = _wfopen(path.c_str(), L"rb");
		if (!f)
			return false;
		char buf[65536];
		size_t got;
		while ((got = fread(buf, 1, sizeof(buf), f)) > 0)
			out.append(buf, got);
		fclose(f);
		return true;
	};
	std::string mine, theirs;
	const bool update = readAll(plugs + L"ZZ_Jef.zsc", theirs) && readAll(zsc, mine) && mine != theirs;
	const std::wstring data = plugs + L"Jef_Data\\";
	CreateDirectoryW(data.c_str(), nullptr);
	const wchar_t* files[2] = {L"Jef64.dll", L"trash.psd"};
	for (const wchar_t* f : files) {
		const std::wstring from = own + f, to = data + f;
		if (!CopyFileW(from.c_str(), to.c_str(), FALSE)) {
			// The installed DLL is loaded (ZBrush started with it): a loaded
			// DLL can be renamed, then replaced.
			const std::wstring old = to + L".old";
			DeleteFileW(old.c_str());
			if (!MoveFileExW(to.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING) || !CopyFileW(from.c_str(), to.c_str(), FALSE))
				return -1;
		}
	}
	// Installed as ZZ_Jef.zsc: ZBrush loads ZPlugs64's plugins in name
	// order, and an update (the installed copy loading this folder's
	// Jef.txt at startup) stops the plugins after it from loading, so Jef
	// goes last. A Jef.zsc from before is removed (it would load twice).
	if (!CopyFileW(zsc.c_str(), (plugs + L"ZZ_Jef.zsc").c_str(), FALSE))
		return -1;
	DeleteFileW((plugs + L"Jef.zsc").c_str());
	// Where it was installed from, for the installed copy to update itself
	// at startup when that folder has another build: the folder, then a 0
	// byte (ZScript's MemReadString reads up to it).
	if (FILE* f = _wfopen((data + L"source.txt").c_str(), L"wb")) {
		char path[MAX_PATH * 2] = {0};
		WideCharToMultiByte(CP_ACP, 0, parent.c_str(), -1, path, sizeof(path), nullptr, nullptr);
		fwrite(path, 1, strlen(path) + 1, f);
		fclose(f);
	}
	ProjectLog(update ? "installed (an update) into" : "installed into", plugs);
	done = update ? 2 : 1;
	return static_cast<float>(done);
}


// ---------------------------------------------------------------------------
// About + Hotkeys: a modal window over ZBrush with the running build and a
// table of Jef's hotkeys. Clicking a hotkey asks for the new keys in a popup:
// Enter sets them, Esc cancels, Backspace sets none. The script passes the
// current codes ("show build c0 .. c8", ZBrush's codes: the key's lower-case
// character + 256 Shift + 512 Ctrl + 1024 Alt) and applies the result with
// ISetHotkey ("get i"). Set ones are kept in hotkeys.txt ("saved i", -1 when
// there is none), which the script applies at every start.
// ---------------------------------------------------------------------------
extern "C" IMAGE_DOS_HEADER __ImageBase;

static const int kHotkeyCount = 9;
static const wchar_t* const kHotkeyNames[kHotkeyCount] = {
	L"Overlay", L"Overlay Off", L"Classic Mode", L"PureRef Mode", L"Swap Side",
	L"Move + Scale Gizmo", L"Auto Fit to Model", L"Multiview", L"Add to Current"};
static const int kHotkeyDefaults[kHotkeyCount] = {1647, 1903, 1635, 1648, 1651, 1633, 1638, 1645, 1644};

static struct HotkeyDlg {
	int code[kHotkeyCount] = {};
	int start[kHotkeyCount] = {};
	int scriptBuild = 0;
	int capture = -1;      // the row being set, or -1
	int pending = -1;      // the code chosen in the popup (0 = none), -1 none yet
	int hover = -1;        // row under the mouse; 100 Defaults, 101 Close
	bool done = false;
	std::wstring note, error;
	double s = 1;          // DPI scale
	HFONT font = nullptr, bold = nullptr, big = nullptr, small = nullptr;
} gHk;

static std::wstring HotkeyText(int code)
{
	if (code <= 0)
		return L"None";
	std::wstring t;
	if (code & 512)
		t += L"Ctrl+";
	if (code & 1024)
		t += L"Alt+";
	if (code & 256)
		t += L"Shift+";
	const wchar_t c = static_cast<wchar_t>(code & 255);
	t += static_cast<wchar_t>(c >= L'a' && c <= L'z' ? c - 32 : c);
	return t;
}

static int HotkeyMods()
{
	return (GetKeyState(VK_SHIFT) < 0 ? 256 : 0) | (GetKeyState(VK_CONTROL) < 0 ? 512 : 0) | (GetKeyState(VK_MENU) < 0 ? 1024 : 0);
}

// The character ZBrush codes a key by: letters lower case, digits, and the
// unshifted symbol keys. 0 for keys ZBrush has no character for.
static int HotkeyChar(UINT vk)
{
	if (vk >= 'A' && vk <= 'Z')
		return static_cast<int>(vk - 'A' + 'a');
	if (vk >= '0' && vk <= '9')
		return static_cast<int>(vk);
	const UINT c = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0x7FFF;
	return c > 32 && c < 127 && !(c >= 'A' && c <= 'Z') ? static_cast<int>(c) : 0;
}

static std::wstring HotkeyFile() { return DataFolder() + L"hotkeys.txt"; }

static bool HotkeyLoad(int out[kHotkeyCount])
{
	FILE* f = _wfopen(HotkeyFile().c_str(), L"r");
	if (!f)
		return false;
	bool ok = true;
	for (int i = 0; i < kHotkeyCount && ok; ++i)
		ok = fscanf(f, "%d", &out[i]) == 1;
	fclose(f);
	return ok;
}

static void HotkeySave()
{
	if (FILE* f = _wfopen(HotkeyFile().c_str(), L"w")) {
		for (int i = 0; i < kHotkeyCount; ++i)
			fprintf(f, "%d%s", gHk.code[i], i + 1 < kHotkeyCount ? " " : "\n");
		fclose(f);
	}
}

// Layout, in logical pixels (times gHk.s).
static const int kHkW = 470, kHkRow0 = 112, kHkRowH = 32, kHkKeyX = 270, kHkKeyW = 180;
static int HkBottom() { return kHkRow0 + kHotkeyCount * kHkRowH + 16; }
static int HkHeight() { return HkBottom() + 90; }
static RECT HkRect(int x, int y, int w, int h)
{
	const double s = gHk.s;
	return {static_cast<LONG>(x * s), static_cast<LONG>(y * s), static_cast<LONG>((x + w) * s), static_cast<LONG>((y + h) * s)};
}
static RECT HkKeyRect(int row) { return HkRect(kHkKeyX, kHkRow0 + row * kHkRowH + 3, kHkKeyW, kHkRowH - 6); }
static RECT HkDefaultsRect() { return HkRect(20, HkBottom() + 42, 120, 30); }
static RECT HkCloseRect() { return HkRect(kHkW - 140, HkBottom() + 42, 120, 30); }
static RECT HkPopupRect() { return HkRect(kHkW / 2 - 190, kHkRow0 + 20, 380, 150); }

static void HkFill(HDC dc, const RECT& r, COLORREF c)
{
	HBRUSH b = CreateSolidBrush(c);
	FillRect(dc, &r, b);
	DeleteObject(b);
}
static void HkFrame(HDC dc, const RECT& r, COLORREF c)
{
	HBRUSH b = CreateSolidBrush(c);
	FrameRect(dc, &r, b);
	DeleteObject(b);
}
static void HkText(HDC dc, const std::wstring& t, RECT r, HFONT f, COLORREF c, UINT fmt)
{
	SelectObject(dc, f);
	SetTextColor(dc, c);
	DrawTextW(dc, t.c_str(), static_cast<int>(t.size()), &r, fmt | DT_NOPREFIX);
}

static void HkPaint(HWND w, HDC out)
{
	RECT cr;
	GetClientRect(w, &cr);
	HDC dc = CreateCompatibleDC(out);
	HBITMAP bmp = CreateCompatibleBitmap(out, cr.right, cr.bottom);
	HGDIOBJ oldBmp = SelectObject(dc, bmp);
	SetBkMode(dc, TRANSPARENT);
	const COLORREF bg = RGB(38, 38, 38), panel = RGB(48, 48, 48), text = RGB(222, 222, 222), dim = RGB(150, 150, 150),
		orange = RGB(236, 142, 36), keyBg = RGB(26, 26, 26), red = RGB(235, 90, 80);
	HkFill(dc, cr, bg);
	const UINT left = DT_LEFT | DT_VCENTER | DT_SINGLELINE, centre = DT_CENTER | DT_VCENTER | DT_SINGLELINE;

	HkText(dc, L"Jef", HkRect(20, 14, 60, 32), gHk.big, orange, left);
	HkText(dc, L"build " + std::to_wstring(gHk.scriptBuild), HkRect(66, 14, 200, 32), gHk.bold, text, left);
	std::wstring dll = L"Helper DLL build " + std::to_wstring(kDllBuild);
	if (gHk.scriptBuild != kDllBuild)
		dll += L" (the plugin needs " + std::to_wstring(gHk.scriptBuild) + L": restart ZBrush)";
	HkText(dc, dll, HkRect(20, 46, kHkW - 40, 18), gHk.small, gHk.scriptBuild != kDllBuild ? red : dim, left);
	HkText(dc, DllFolder(), HkRect(20, 64, kHkW - 40, 18), gHk.small, dim, left | DT_PATH_ELLIPSIS);

	HkFill(dc, HkRect(20, 90, kHkW - 40, 1), panel);
	HkText(dc, L"Hotkeys", HkRect(20, 92, 200, 20), gHk.bold, text, left);
	HkText(dc, L"Click one to change it", HkRect(kHkW - 220, 92, 200, 20), gHk.small, dim, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

	for (int i = 0; i < kHotkeyCount; ++i) {
		const int y = kHkRow0 + i * kHkRowH;
		if (i % 2)
			HkFill(dc, HkRect(20, y, kHkW - 40, kHkRowH), RGB(43, 43, 43));
		HkText(dc, kHotkeyNames[i], HkRect(30, y, 230, kHkRowH), gHk.font, text, left);
		const RECT k = HkKeyRect(i);
		const bool active = gHk.capture == i, hot = gHk.hover == i && gHk.capture < 0;
		HkFill(dc, k, active ? RGB(70, 50, 25) : hot ? RGB(58, 58, 58) : keyBg);
		HkFrame(dc, k, active || hot ? orange : RGB(70, 70, 70));
		HkText(dc, active ? L"Press keys\x2026" : HotkeyText(gHk.code[i]), k, gHk.font, gHk.code[i] > 0 || active ? text : dim, centre);
	}

	HkText(dc, gHk.note.empty() ? std::wstring(L"Avoid keys ZBrush already uses: ZBrush's own hotkey may win.") : gHk.note,
		HkRect(20, HkBottom() + 6, kHkW - 40, 30), gHk.small, gHk.note.empty() ? dim : orange, DT_LEFT | DT_WORDBREAK);
	const RECT d = HkDefaultsRect(), c = HkCloseRect();
	HkFill(dc, d, gHk.hover == 100 ? RGB(66, 66, 66) : panel);
	HkFrame(dc, d, RGB(80, 80, 80));
	HkText(dc, L"Defaults", d, gHk.font, text, centre);
	HkFill(dc, c, gHk.hover == 101 ? RGB(250, 160, 60) : orange);
	HkText(dc, L"Close", c, gHk.bold, RGB(20, 20, 20), centre);

	if (gHk.capture >= 0) {
		// Dim everything behind the popup.
		BLENDFUNCTION bf = {AC_SRC_OVER, 0, 150, 0};
		HDC shade = CreateCompatibleDC(dc);
		HBITMAP sb = CreateCompatibleBitmap(dc, 1, 1);
		HGDIOBJ os = SelectObject(shade, sb);
		SetPixel(shade, 0, 0, RGB(0, 0, 0));
		AlphaBlend(dc, 0, 0, cr.right, cr.bottom, shade, 0, 0, 1, 1, bf);
		SelectObject(shade, os);
		DeleteObject(sb);
		DeleteDC(shade);
		const RECT p = HkPopupRect();
		HkFill(dc, p, RGB(52, 52, 52));
		HkFrame(dc, p, orange);
		const int px = kHkW / 2 - 190, py = kHkRow0 + 20;
		HkText(dc, std::wstring(L"New hotkey for ") + kHotkeyNames[gHk.capture], HkRect(px, py + 10, 380, 22), gHk.bold, text, centre);
		std::wstring shown;
		if (gHk.pending >= 0)
			shown = HotkeyText(gHk.pending);
		else {
			const int m = HotkeyMods();
			shown = m ? HotkeyText(m | '?') : L"Press the keys";
			if (m)
				shown.back() = L'\x2026';
		}
		HkText(dc, shown, HkRect(px, py + 38, 380, 40), gHk.big, gHk.pending >= 0 ? orange : dim, centre);
		HkText(dc, gHk.error.empty() ? std::wstring(L"Enter to set   \x00B7   Esc to cancel   \x00B7   Backspace for none") : gHk.error,
			HkRect(px, py + 86, 380, 20), gHk.small, gHk.error.empty() ? text : red, centre);
		HkText(dc, L"Ctrl, Alt and Shift with a letter, number or symbol key", HkRect(px, py + 110, 380, 20), gHk.small, dim, centre);
	}
	BitBlt(out, 0, 0, cr.right, cr.bottom, dc, 0, 0, SRCCOPY);
	SelectObject(dc, oldBmp);
	DeleteObject(bmp);
	DeleteDC(dc);
}

static int HkHit(int x, int y)
{
	const POINT p = {x, y};
	RECT r;
	for (int i = 0; i < kHotkeyCount; ++i)
		if (r = HkKeyRect(i), PtInRect(&r, p))
			return i;
	if (r = HkDefaultsRect(), PtInRect(&r, p))
		return 100;
	if (r = HkCloseRect(), PtInRect(&r, p))
		return 101;
	return -1;
}

static void HkCommit()
{
	const int row = gHk.capture, code = gHk.pending;
	gHk.note.clear();
	if (code > 0)
		for (int i = 0; i < kHotkeyCount; ++i)
			if (i != row && gHk.code[i] == code) {
				gHk.code[i] = 0;
				gHk.note = HotkeyText(code) + L" moved from " + kHotkeyNames[i] + L" to " + kHotkeyNames[row] + L".";
			}
	gHk.code[row] = code;
	gHk.capture = -1;
}

static LRESULT CALLBACK HkProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(w, &ps);
		HkPaint(w, dc);
		EndPaint(w, &ps);
		return 0;
	}
	case WM_ERASEBKGND:
		return 1;
	case WM_MOUSEMOVE: {
		const int h = HkHit(static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)));
		if (h != gHk.hover) {
			gHk.hover = h;
			InvalidateRect(w, nullptr, FALSE);
		}
		TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, w, 0};
		TrackMouseEvent(&t);
		return 0;
	}
	case WM_MOUSELEAVE:
		gHk.hover = -1;
		InvalidateRect(w, nullptr, FALSE);
		return 0;
	case WM_LBUTTONDOWN: {
		const int h = HkHit(static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)));
		if (gHk.capture >= 0) {
			const RECT p = HkPopupRect();
			const POINT pt = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
			if (!PtInRect(&p, pt))
				gHk.capture = -1;  // a click off the popup cancels
		} else if (h >= 0 && h < kHotkeyCount) {
			gHk.capture = h;
			gHk.pending = -1;
			gHk.error.clear();
		} else if (h == 100) {
			memcpy(gHk.code, kHotkeyDefaults, sizeof gHk.code);
			gHk.note = L"Jef's default hotkeys are back.";
		} else if (h == 101) {
			gHk.done = true;
		}
		InvalidateRect(w, nullptr, FALSE);
		return 0;
	}
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN: {
		const UINT vk = static_cast<UINT>(wp);
		if (gHk.capture < 0) {
			if (vk == VK_ESCAPE || vk == VK_RETURN)
				gHk.done = true;
			return 0;
		}
		if (vk == VK_ESCAPE) {
			gHk.capture = -1;
		} else if (vk == VK_RETURN) {
			if (gHk.pending >= 0)
				HkCommit();
			else
				gHk.error = L"Press the new keys first (Esc cancels).";
		} else if (vk == VK_BACK || vk == VK_DELETE) {
			gHk.pending = 0;
			gHk.error.clear();
		} else if (vk != VK_SHIFT && vk != VK_CONTROL && vk != VK_MENU && vk != VK_LWIN && vk != VK_RWIN) {
			const int c = HotkeyChar(vk);
			if (c) {
				gHk.pending = c | HotkeyMods();
				gHk.error.clear();
			} else {
				gHk.error = L"ZBrush can't use that key for a hotkey: use a letter, number or symbol.";
			}
		}
		InvalidateRect(w, nullptr, FALSE);
		return 0;
	}
	case WM_KEYUP:
	case WM_SYSKEYUP:
		InvalidateRect(w, nullptr, FALSE);  // the modifiers shown while choosing
		return 0;
	case WM_CHAR:
	case WM_SYSCHAR:
		return 0;  // no beep for Alt+key
	case WM_CLOSE:
		gHk.done = true;
		return 0;
	}
	return DefWindowProcW(w, msg, wp, lp);
}

static HWND HkOwner()
{
	HWND f = GetForegroundWindow();
	DWORD pid = 0;
	if (f)
		GetWindowThreadProcessId(f, &pid);
	if (f && pid == GetCurrentProcessId())
		return GetAncestor(f, GA_ROOTOWNER);
	return gZBrushWnd;
}

// "show build c0 .. c8": the window; returns 1 + the number of hotkeys
// changed. "get i": row i's code after it. "saved i": row i from
// hotkeys.txt, or -1.
ZFUNC RSHotkeys(char* text, double, char*, int, char*, int, char**)
{
	char mode[16] = {};
	int n = 0;
	if (!text || sscanf(text, "%15s%n", mode, &n) != 1)
		return -1;
	const char* rest = text + n;
	if (!strcmp(mode, "get") || !strcmp(mode, "saved")) {
		const int i = atoi(rest);
		if (i < 0 || i >= kHotkeyCount)
			return -1;
		if (!strcmp(mode, "get"))
			return static_cast<float>(gHk.code[i]);
		int saved[kHotkeyCount];
		return HotkeyLoad(saved) ? static_cast<float>(saved[i]) : -1.0f;
	}
	if (strcmp(mode, "show"))
		return -1;
	int used = 0;
	gHk.scriptBuild = static_cast<int>(strtol(rest, const_cast<char**>(&rest), 10));
	for (int i = 0; i < kHotkeyCount; ++i) {
		char* end = nullptr;
		const long v = strtol(rest, &end, 10);
		gHk.code[i] = end != rest && v >= 0 ? static_cast<int>(v) : 0;
		used += end != rest;
		rest = end;
	}
	memcpy(gHk.start, gHk.code, sizeof gHk.code);
	gHk.capture = gHk.pending = gHk.hover = -1;
	gHk.done = false;
	gHk.note.clear();
	gHk.error.clear();

	HWND owner = HkOwner();
	HDC sdc = GetDC(nullptr);
	gHk.s = GetDeviceCaps(sdc, LOGPIXELSY) / 96.0;
	ReleaseDC(nullptr, sdc);
	auto mk = [](int px, int weight) {
		return CreateFontW(-static_cast<int>(px * gHk.s), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
	};
	gHk.font = mk(14, FW_NORMAL);
	gHk.bold = mk(14, FW_SEMIBOLD);
	gHk.big = mk(22, FW_SEMIBOLD);
	gHk.small = mk(12, FW_NORMAL);

	HINSTANCE inst = reinterpret_cast<HINSTANCE>(&__ImageBase);
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW wc = {sizeof wc};
		wc.lpfnWndProc = HkProc;
		wc.hInstance = inst;
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
		wc.lpszClassName = L"JefHotkeys";
		registered = RegisterClassExW(&wc) != 0;
	}
	const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU, ex = WS_EX_DLGMODALFRAME;
	RECT r = {0, 0, static_cast<LONG>(kHkW * gHk.s), static_cast<LONG>(HkHeight() * gHk.s)};
	AdjustWindowRectEx(&r, style, FALSE, ex);
	RECT o = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
	if (owner)
		GetWindowRect(owner, &o);
	const int ww = r.right - r.left, wh = r.bottom - r.top;
	HWND w = CreateWindowExW(ex, L"JefHotkeys", L"Jef: About + Hotkeys", style, (o.left + o.right - ww) / 2, (o.top + o.bottom - wh) / 2,
		ww, wh, owner, nullptr, inst, nullptr);
	if (!w)
		return -1;
	// A dark title bar where Windows has one (DWMWA_USE_IMMERSIVE_DARK_MODE).
	if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {
		using SetAttr = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
		if (auto set = reinterpret_cast<SetAttr>(GetProcAddress(dwm, "DwmSetWindowAttribute"))) {
			const BOOL on = TRUE;
			set(w, 20, &on, sizeof on);
		}
		FreeLibrary(dwm);
	}
	if (owner)
		EnableWindow(owner, FALSE);
	ShowWindow(w, SW_SHOW);
	SetForegroundWindow(w);
	SetFocus(w);
	MSG m;
	bool quit = false;
	while (!gHk.done) {
		const BOOL got = GetMessageW(&m, nullptr, 0, 0);
		if (got <= 0) {
			quit = got == 0;
			break;
		}
		DispatchMessageW(&m);  // no TranslateMessage: keys are read as keys
	}
	if (owner) {
		EnableWindow(owner, TRUE);
		SetForegroundWindow(owner);
	}
	DestroyWindow(w);
	for (HFONT* f : {&gHk.font, &gHk.bold, &gHk.big, &gHk.small}) {
		DeleteObject(*f);
		*f = nullptr;
	}
	if (quit)
		PostQuitMessage(static_cast<int>(m.wParam));
	int changed = 0;
	for (int i = 0; i < kHotkeyCount; ++i)
		changed += gHk.code[i] != gHk.start[i];
	if (changed)
		HotkeySave();
	char line[160];
	sprintf_s(line, "about + hotkeys: %d codes read, %d changed", used, changed);
	if (FILE* f = _wfopen((DataFolder() + L"nav_log.txt").c_str(), L"ab")) {
		fprintf(f, "%lu %s\n", GetTickCount(), line);
		fclose(f);
	}
	return static_cast<float>(1 + changed);
}
