// ReferenceScaler64.dll
// Helper for ReferenceScaler.txt. ZScript cannot resize images, so this DLL
// renders the reference image, scaled and positioned, into a document-sized
// PNG that the script imports as a texture and paints in with Color > FillLayer.
//
// All functions use the ZScript [FileExecute] calling convention and return
// 1 on success or a negative error code. See JefStorage.h for user data locations.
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
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>
#include "AutoFit.h"
#include "AutoFitFeatures.h"
#include "AutoFitGeometry.h"
#include "AutoFitProfile.h"
#include "ZbNative.h"
#pragma comment(lib, "comdlg32.lib")  // Board Mode's file dialog
#include <commctrl.h>
#pragma comment(lib, "comctl32.lib")  // SetWindowSubclass: the board's question when ZBrush closes
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")  // WIC, for images GDI+ cannot read

#if __has_include(<winrt/Windows.Media.FaceAnalysis.h>)
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.FaceAnalysis.h>
#include <winrt/Windows.Storage.Streams.h>
#pragma comment(lib, "windowsapp.lib")
#endif

// Windows' headers define these as macros (rpcndr.h), which MSVC sees.
#undef small
#undef near

#define ZFUNC extern "C" __declspec(dllexport) float
ZFUNC RSStatus(char*, double, char*, int, char*, int, char**);
static void ShowAdjustHint();
static void ClearAdjustHint();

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

// Where the DLL writes (frames and logs): its own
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

// Logging (nav_log.txt, and the frames\ and autofit_case\ dumps) is off
// unless a hidden setting turns it on: %LOCALAPPDATA%\Jef\Settings\logging.txt
// starting with "on". It is outside the plugin folder, so it stays as set
// across builds and reinstalls until it is changed. Read straight from the
// environment (not through jefstore, whose first use sets up storage and
// could itself log), and checked again every 2 seconds, so turning it on or
// off takes effect without restarting ZBrush.
static std::wstring LoggingSettingPath()
{
	wchar_t base[MAX_PATH] = {};
	const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
	if (n == 0 || n >= MAX_PATH)
		return L"";
	return std::wstring(base) + L"\\Jef\\Settings\\logging.txt";
}

static std::atomic<int> gLoggingOn{-1};
static std::atomic<unsigned long long> gLoggingCheckedAt{0};
static bool gTesting = false;

static bool LoggingOn()
{
	// The tests log to their own data folder (replays read their timings).
	if (gTesting)
		return true;
	const unsigned long long now = GetTickCount64();
	if (gLoggingOn.load() < 0 || now - gLoggingCheckedAt.load() >= 2000) {
		bool on = false;
		const std::wstring path = LoggingSettingPath();
		if (FILE* f = path.empty() ? nullptr : _wfopen(path.c_str(), L"rb")) {
			char text[8] = {};
			const size_t got = fread(text, 1, sizeof text - 1, f);
			fclose(f);
			size_t at = got >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF ? 3 : 0;
			on = got >= at + 2 && (text[at] == 'o' || text[at] == 'O') && (text[at + 1] == 'n' || text[at + 1] == 'N');
		}
		gLoggingOn.store(on ? 1 : 0);
		gLoggingCheckedAt.store(now);
	}
	return gLoggingOn.load() == 1;
}

// nav_log.txt for appending, or nullptr while logging is off.
static FILE* OpenLog()
{
	if (!LoggingOn())
		return nullptr;
	const std::wstring path = DataFolder() + L"nav_log.txt";
	return _wfopen(path.c_str(), L"ab");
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

static std::string Utf8(const std::wstring& w);
#include "JefStorage.h"

static void RememberProject(const std::wstring& dir)
{
	jefstore::WriteFileSafe(jefstore::Settings() + L"last_project.txt", [&](FILE* f) { fputs(Utf8(jefstore::Portable(dir)).c_str(), f); });
}

// A project holds its own views, masks, display settings and image copies.
static std::wstring gProjectDir;
static bool gProjectTried = false;
static std::atomic<uint64_t> gReferenceProjectRevision{0};

static std::wstring ProjectFolder()
{
	if (!gProjectTried) {
		gProjectTried = true;
		if (FILE* f = jefstore::OpenRead(jefstore::Settings() + L"last_project.txt")) {
			char buf[1024] = {0};
			buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0;
			fclose(f);
			buf[strcspn(buf, "\r\n")] = 0;
			const std::wstring w = jefstore::Expand(Widen(buf));
			const std::wstring dir = jefstore::ImportProject(w);
			const DWORD attr = dir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(jefstore::ReadPath(dir).c_str());
			if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
				gProjectDir = dir;
				if (dir != w) RememberProject(dir);
			}
		}
	}
	return gProjectDir.empty() ? jefstore::Settings() : jefstore::Rebase(gProjectDir);
}

// An image path as stored: relative ones are in the project folder.
static std::wstring ResolveImage(const std::string& path, const std::wstring* project = nullptr)
{
	if (path.starts_with("@Jef\\")) return jefstore::ImagePath(Widen(path.c_str()));
	const bool absolute = path.size() > 1 && (path[1] == ':' || (path[0] == '\\' && path[1] == '\\'));
	return absolute ? Widen(path.c_str()) : (project ? *project : ProjectFolder()) + Widen(path.c_str());
}

static void StartGdiplus()
{
	static std::mutex startup;
	std::lock_guard lock(startup);
	if (!gGdiplusToken) {
		Gdiplus::GdiplusStartupInput input;
		Gdiplus::GdiplusStartup(&gGdiplusToken, &input, nullptr);
	}
}

// The reference path is kept in reference_path.txt so it survives ZBrush
// unloading the DLL between calls.
static std::wstring ConfigPath()
{
	return jefstore::Settings() + L"reference_path.txt";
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
	if (FILE* f = OpenLog()) {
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
	if (!jefstore::WriteFileSafe(AnchorPath(), [&](FILE* f) {
		fprintf(f, "%.6f %.6f %.6f %.6f %.6f %.6f\n", v[0], v[1], v[2], v[3], v[4], v[5]);
	})) return -1;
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
	if (FILE* f = jefstore::OpenRead(AnchorPath())) {
		if (fscanf(f, "%lf %lf %lf %lf %lf %lf", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
			v[0] = 0;
		fclose(f);
	}
	return v[0] > 0 ? static_cast<float>(v[i]) : 0;
}

// The DLL's build number, so the script can tell when ZBrush still has an
// older DLL loaded (the overlay keeps it loaded until ZBrush closes).
static const int kDllBuild = 506;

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
	double clientX = 0, clientY = 0;  // the same in ZBrush's window (client) pixels: still right while the window moves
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
static struct { double d[3][3]; double pivot; } gTestCam = {};

static CRITICAL_SECTION gOverlayLock;
static bool gOverlayLockReady = false;
static OverlayState gOverlay;
// Overlay can be lit before a 3D tool is in Edit. Only visible starts
// rendering and tracking. Waiting lasts for this ZBrush session only.
static std::atomic<bool> gOverlayWaiting{false};
static void SetOverlayWaiting(bool wait);
static HWND gOverlayWnd = nullptr;
static DWORD gOverlayThreadId = 0;
static const UINT WM_RS_REDRAW = WM_APP + 1;
static const UINT WM_RS_AUTOFIT = WM_APP + 3;  // lParam: the AutoFitPhoto RSAutoFit read
static const UINT WM_RS_ADJUSTUNDO = WM_APP + 4;
struct AutoFitPhoto;
static int AutoFitOnOverlay(AutoFitPhoto* pressed = nullptr);
static void RequestPlacementLog(const char* why, DWORD delay);
static void LogPlacement(const char* why);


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
static std::atomic<bool> gNativeModalActive{false};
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
// Alt-drag belongs to ZBrush so its camera can pan while the gizmo is on.
// A low-level mouse and keyboard hook takes them, on its own thread so
// ZBrush's drawing never delays the system's input: ZBrush reads the buttons'
// state as well as their messages, and only a low-level hook keeps both from
// it.
static std::atomic<bool> gAdjust{false};
static volatile bool gAdjustEscape = false;  // Esc pressed or clicked off the image: the worker turns Adjust Image off
static bool gAdjustEatUp = false;  // the click that ended Adjust Image: ZBrush sees neither its down nor its up
extern "C" IMAGE_DOS_HEADER __ImageBase;
static void ProjectLog(const char* what, const std::wstring& path);
static constexpr ULONG_PTR kJefNativeKey = 0x4A45464B;
static HHOOK gMouseHook = nullptr, gKeyHook = nullptr;
static volatile LONG gKeyHookOwned = 0;  // 1 once a thread has put in the key hook (JefKeyInstall, or the overlay's)
static bool AdjustMouse(WPARAM wp, POINT pt);
// What Adjust Image made of its last button down, for the log. Written under
// gOverlayLock; the mouse hook logs it after letting go of the lock.
static char gAdjustClickNote[900];
static bool BoardMouse(WPARAM wp, POINT pt);
static bool CanvasAt(POINT screen);
static int KeyAt(POINT screen);  // the key's value there (gKeyShare's meaning), -1 off it
static bool BoardOn();  // Board Mode
static bool BoardWindowUp();
static bool BoardKeyHook(DWORD vk, bool down);
static bool JefKeyHook(DWORD vk, bool down);
static bool BoardWheelHook(POINT pt, int delta);
static bool BoardWheelPost(int delta);
static bool MultiButtonOn();  // PureRef: its panel has the Multiview button
static bool MultiButtonMouse(WPARAM wp, POINT pt);
static bool FitPointMouse(WPARAM wp);
static bool PanelResizeMouse(WPARAM event);
static bool gMultiButtonEatUp = false;  // the click on it: ZBrush sees neither its down nor its up

static LRESULT CALLBACK MouseHook(int code, WPARAM wp, LPARAM lp)
{
	if (code != HC_ACTION)
		return CallNextHookEx(gMouseHook, code, wp, lp);
	// A captured release belongs to the divider even after leaving the panel.
	if (PanelResizeMouse(wp)) return 1;
	if (gNativeModalActive) {
		if (gAdjust && (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN))
			if (FILE* f = OpenLog()) {
				fprintf(f, "%lu gizmo button down while a ZBrush dialog is up: ZBrush gets the click\n", GetTickCount());
				fclose(f);
			}
		if (wp == WM_LBUTTONUP)
			gMultiButtonEatUp = false;
		if (wp == WM_LBUTTONUP || wp == WM_RBUTTONUP)
			gAdjustEatUp = false;
		return CallNextHookEx(gMouseHook, code, wp, lp);
	}
	if (FitPointMouse(wp)) return 1;
	const MSLLHOOKSTRUCT* m = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
	if (!gAdjust && !gAdjustEatUp && !BoardOn()) {
		// Only the Multiview button: a left click, nothing else (no lock
		// for the cursor's moves, which must never wait).
		if (wp == WM_LBUTTONUP && gMultiButtonEatUp) {
			gMultiButtonEatUp = false;
			return 1;
		}
		if (wp != WM_LBUTTONDOWN || !MultiButtonOn())
			return CallNextHookEx(gMouseHook, code, wp, lp);
		EnterCriticalSection(&gOverlayLock);
		const bool eaten = MultiButtonMouse(wp, m->pt);
		LeaveCriticalSection(&gOverlayLock);
		return eaten ? 1 : CallNextHookEx(gMouseHook, code, wp, lp);
	}
	// The wheel over the board's window goes to the window at once, without
	// the lock: a hook that waits too long is passed over, and ZBrush then
	// scrolls whatever is under the cursor too.
	if (wp == WM_MOUSEWHEEL && !gAdjust && BoardOn() && BoardWheelPost(static_cast<short>(HIWORD(m->mouseData))))
		return 1;
	// With the board's window up it has the mouse itself: nothing more here,
	// and no lock. Waiting for the lock on every move while a fast drag
	// redraws the board made this hook time out, and Windows drops a hook
	// that keeps timing out.
	if (!gAdjust && !gAdjustEatUp && BoardOn() && BoardWindowUp())
		return CallNextHookEx(gMouseHook, code, wp, lp);
	bool eaten = false;
	char note[sizeof gAdjustClickNote] = "";
	// The hook's point is in physical screen pixels; ZBrush (not DPI aware),
	// the overlay and the board work in its logical ones. On a display scaled
	// 150% the raw point is 1.5 times further out: build 486 logged clicks on
	// the gizmo at overlay 1244 606 on a 900 x 685 overlay, every one passed
	// to ZBrush, which turned the model. (The other hook handlers read
	// GetCursorPos, already logical.)
	POINT at = m->pt;
	if (!gZBrushWnd || !PhysicalToLogicalPointForPerMonitorDPI(gZBrushWnd, &at))
		at = m->pt;
	const DWORD waitFrom = GetTickCount();
	EnterCriticalSection(&gOverlayLock);
	const DWORD waited = GetTickCount() - waitFrom;
	if (gAdjustEatUp && (wp == WM_LBUTTONUP || wp == WM_RBUTTONUP)) {
		gAdjustEatUp = false;
		eaten = true;
	} else if (gAdjust) {
		const bool down = wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN;
		if (down)
			gAdjustClickNote[0] = 0;
		eaten = AdjustMouse(wp, at);
		if (down) {
			sprintf_s(note, "(physical %ld %ld) ", m->pt.x, m->pt.y);
			strncat_s(note, gAdjustClickNote, _TRUNCATE);
		}
	} else if (BoardOn()) {
		eaten = wp == WM_MOUSEWHEEL ? BoardWheelHook(m->pt, static_cast<short>(HIWORD(m->mouseData))) : BoardMouse(wp, at);
	}
	LeaveCriticalSection(&gOverlayLock);
	// Windows passes a low-level hook over when it takes too long, and in
	// the end removes it: a long wait for the lock is worth knowing about.
	if ((note[0] || (gAdjust && waited >= 50)) && LoggingOn())
		if (FILE* f = OpenLog()) {
			if (waited >= 50)
				fprintf(f, "%lu gizmo: the mouse hook waited %lu ms for the overlay lock\n", GetTickCount(), waited);
			if (note[0])
				fprintf(f, "%lu %s\n", GetTickCount(), note);
			fclose(f);
		}
	return eaten ? 1 : CallNextHookEx(gMouseHook, code, wp, lp);
}

static LRESULT CALLBACK KeyHook(int code, WPARAM wp, LPARAM lp)
{
	if (code == HC_ACTION) {
		const KBDLLHOOKSTRUCT* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
		const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
		// Tablet and remapper keys can be injected too. Only keys Jef
		// deliberately sends to ZBrush bypass its shortcut handling.
		if (k->dwExtraInfo != kJefNativeKey && (!gAdjust || !down) && JefKeyHook(k->vkCode, down))
			return 1;
	}
	if (code == HC_ACTION && gAdjust) {
		const KBDLLHOOKSTRUCT* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
		const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
		if (k->vkCode == VK_ESCAPE && down)
			gAdjustEscape = true;
		// Enter completes it too. ZBrush does not see this one, so it cannot
		// act on the key as well.
		if (k->vkCode == VK_RETURN && ZBrushInFront()) {
			if (down)
				gAdjustEscape = true;
			return 1;
		}
		// Adjust Image's own undo and redo, which ZBrush does not see (its
		// undo would take back sculpting instead).
		if ((k->vkCode == 'Z' || k->vkCode == 'Y') && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && ZBrushInFront()) {
			if (down)
				PostMessageW(gOverlayWnd, WM_RS_ADJUSTUNDO, k->vkCode == 'Y' || (GetAsyncKeyState(VK_SHIFT) & 0x8000), 0);
			return 1;
		}
	} else if (code == HC_ACTION) {
		const KBDLLHOOKSTRUCT* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
		if (BoardKeyHook(k->vkCode, wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN))
			return 1;
	}
	return CallNextHookEx(gKeyHook, code, wp, lp);
}

static void InstallKeyboardHook()
{
	gKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyHook, reinterpret_cast<HINSTANCE>(&__ImageBase), 0);
	if (!gKeyHook) {
		const DWORD error = GetLastError();
		InterlockedExchange(&gKeyHookOwned, 0);
		char line[116];
		sprintf_s(line, "hotkeys: could not install the low-level keyboard hook (Windows error %lu)", error);
		ProjectLog(line, L"");
	}
}

static DWORD WINAPI HookThread(LPVOID)
{
	if (InterlockedExchange(&gKeyHookOwned, 1) == 0)
		InstallKeyboardHook();
	gMouseHook = SetWindowsHookExW(WH_MOUSE_LL, MouseHook, GetModuleHandleW(nullptr), 0);
	const DWORD error = gMouseHook ? 0 : GetLastError();
	if (FILE* f = OpenLog()) {
		fprintf(f, "%lu mouse hook: %s (Windows error %lu)\n", GetTickCount(), gMouseHook ? "installed" : "could not be installed", error);
		fclose(f);
	}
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
	uint64_t lastAccess;
	FILETIME written;
	unsigned serial;
};
static unsigned gImageSerial = 0;
static uint64_t gImageAccess = 0;
static volatile LONG gBoardCount = 0;  // Board Mode's images, for the cache's size

static FILETIME WrittenAt(const std::wstring& path)
{
	WIN32_FILE_ATTRIBUTE_DATA data = {};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
		return FILETIME{0, 0};
	return data.ftLastWriteTime;
}
static std::vector<ImageCache> gImages;

// An image through Windows' own codecs (WIC), for what GDI+ cannot read
// (WebP and the like): its size, and its pixels (B, G, R, A, not
// premultiplied, as GDI+'s PixelFormat32bppARGB) if px is given.
static bool WicImage(const std::wstring& path, int& w, int& h, std::vector<uint32_t>* px)
{
	w = h = 0;
	const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	bool ok = false;
	IWICImagingFactory* factory = nullptr;
	IWICBitmapDecoder* decoder = nullptr;
	IWICBitmapFrameDecode* frame = nullptr;
	IWICFormatConverter* conv = nullptr;
	UINT uw = 0, uh = 0;
	// Each step's result, so a failure is logged with the step and the error.
	const char* step = "factory";
	HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
	if (SUCCEEDED(hr)) { step = "decoder"; hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder); }
	if (SUCCEEDED(hr)) { step = "frame"; hr = decoder->GetFrame(0, &frame); }
	if (SUCCEEDED(hr)) { step = "size"; hr = frame->GetSize(&uw, &uh); }
	if (SUCCEEDED(hr) && (uw == 0 || uh == 0)) hr = E_FAIL;
	if (SUCCEEDED(hr) && px) {
		step = "converter";
		hr = factory->CreateFormatConverter(&conv);
		if (SUCCEEDED(hr)) { step = "convert"; hr = conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom); }
		if (SUCCEEDED(hr)) {
			step = "pixels";
			px->resize(static_cast<size_t>(uw) * uh);
			hr = conv->CopyPixels(nullptr, uw * 4, uw * uh * 4, reinterpret_cast<BYTE*>(px->data()));
		}
	}
	ok = SUCCEEDED(hr);
	if (!ok)
		if (FILE* f = OpenLog()) {
			fprintf(f, "%lu WIC could not read an image: %s failed 0x%08lx (COM start 0x%08lx, thread %lu): %ls\n", GetTickCount(), step,
				static_cast<unsigned long>(hr), static_cast<unsigned long>(com), GetCurrentThreadId(), path.c_str());
			fclose(f);
		}
	for (IUnknown* u : {static_cast<IUnknown*>(conv), static_cast<IUnknown*>(frame), static_cast<IUnknown*>(decoder), static_cast<IUnknown*>(factory)})
		if (u)
			u->Release();
	if (SUCCEEDED(com))
		CoUninitialize();
	if (ok) {
		w = static_cast<int>(uw);
		h = static_cast<int>(uh);
	}
	return ok;
}

// A GDI+ bitmap of an image file, through WIC when GDI+ cannot read it
// (WebP). px holds WIC's pixels and must outlive the bitmap.
static std::unique_ptr<Gdiplus::Bitmap> OpenBitmap(const std::wstring& path, std::vector<uint32_t>& px)
{
	StartGdiplus();
	std::unique_ptr<Gdiplus::Bitmap> b(Gdiplus::Bitmap::FromFile(path.c_str()));
	if (b && b->GetLastStatus() == Gdiplus::Ok && b->GetWidth() > 0)
		return b;
	int w = 0, h = 0;
	if (!WicImage(path, w, h, &px))
		return nullptr;
	b.reset(new Gdiplus::Bitmap(w, h, w * 4, PixelFormat32bppARGB, reinterpret_cast<BYTE*>(px.data())));
	if (b->GetLastStatus() != Gdiplus::Ok)
		return nullptr;
	return b;
}

static bool LoadLevels(const std::wstring& path, std::vector<Level>& levels)
{
	levels.clear();
	StartGdiplus();
	Level top;
	Gdiplus::Bitmap* image = Gdiplus::Bitmap::FromFile(path.c_str());
	if (!image || image->GetLastStatus() != Gdiplus::Ok || image->GetWidth() == 0) {
		delete image;
		if (!WicImage(path, top.w, top.h, &top.px))
			return false;
	} else {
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
	}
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
static const std::vector<Level>* LevelsForResolvedPath(const std::wstring& w)
{
	if (w.empty())
		return nullptr;
	const FILETIME written = WrittenAt(w);
	for (size_t i = 0; i < gImages.size(); ++i) {
		ImageCache& c = gImages[i];
		if (c.path != w)
			continue;
		if (CompareFileTime(&c.written, &written) == 0) {
			c.lastAccess = ++gImageAccess;
			return c.levels->empty() ? nullptr : c.levels.get();
		}
		gImages.erase(gImages.begin() + i);
		break;
	}
	if (gImages.size() >= 4 + static_cast<size_t>(gBoardCount)) {
		size_t oldest = 0;
		for (size_t i = 1; i < gImages.size(); ++i)
			if (gImages[i].lastAccess < gImages[oldest].lastAccess)
				oldest = i;
		gImages.erase(gImages.begin() + oldest);
	}
	gImages.push_back({w, std::make_shared<std::vector<Level>>(), ++gImageAccess, written, ++gImageSerial});
	LoadLevels(w, *gImages.back().levels);
	return gImages.back().levels->empty() ? nullptr : gImages.back().levels.get();
}

static const std::vector<Level>* LevelsFor(const std::string& path)
{
	return path.empty() ? nullptr : LevelsForResolvedPath(ResolveImage(path));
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
struct AdjustStep {
	AdjustState placement;
	std::optional<AdjustState> manualBeforeAutoFit;
};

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

static void AdjustRemember(const AdjustState& before);

static void FinishAdjustDrag()
{
	if (!gAdjustDrag) return;
	gAdjustDrag = 0;
	if (!(AdjustNow() == gAdjust0)) {
		AdjustRemember(gAdjust0);
		SaveAdjustToView();
	}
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
		if (!gAdjustDrag && (GetAsyncKeyState(VK_MENU) & 0x8000))
			return false;
		double x0 = 0, y0 = 0, w = 0, h = 0;
		// Overlay pixels from here on.
		const double mx = pt.x - st.screenX, my = pt.y - st.screenY;
		const bool front = ZBrushInFront(), over = CursorOverOverlay(pt, st), rect = ImageRect(st, x0, y0, w, h);
		// ZBrush's menus and popups over the canvas: those clicks go to
		// ZBrush. Every other click on the canvas is Adjust Image's, so ZBrush
		// never turns the camera (or sculpts) while it is on, the model
		// included.
		const bool canvas = front && over && rect && CanvasAt(pt);
		sprintf_s(gAdjustClickNote, "gizmo %s button down at screen %ld %ld (overlay %.0f %.0f, overlay at %.0f %.0f size %.0f x %.0f): "
			"ZBrush in front %d, over the overlay %d, image placed %d, canvas there %d (key %d), drag already %d",
			wp == WM_LBUTTONDOWN ? "left" : "right", pt.x, pt.y, mx, my, st.screenX, st.screenY, st.docW * k, st.docH * k,
			front, over, rect, canvas, KeyAt(pt), gAdjustDrag);
		if (gAdjustDrag || !canvas) {
			strncat_s(gAdjustClickNote, ": ZBrush gets the click", _TRUNCATE);
			return false;
		}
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
		{
			char more[300];
			sprintf_s(more, "; image %.0f %.0f size %.0f x %.0f turned %.1f, handles' centre %.0f %.0f, cursor from it %.1f %.1f (%.1f), inside %d: drag %d%s",
				x0, y0, w, h, st.imgRot, gx, gy, hx, hy, fromG, inside, drag, drag ? "" : ", off the image: Adjust Image ends");
			strncat_s(gAdjustClickNote, more, _TRUNCATE);
		}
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
		FinishAdjustDrag();
		return true;
	}
	return false;
}

// Ctrl+Z (undo) or Ctrl+Shift+Z (redo) of Adjust Image. Caller holds the lock.
static bool AdjustUndo(bool redo);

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

// Display (gMode): 0 Classic shows the reference behind the model. 1 PureRef
// shows it in a panel at one side of the canvas (right unless gPanelLeft),
// zoomed and panned with the camera as Classic would show it; with gMulti,
// two views (gMultiA above gMultiB) share the panel. 2 Board has the same
// panel, showing any number of images the user places on it (gBoard). Outside
// the panel the background shows gBackGrey.
// gModeBeforeBoard: the mode (0 Classic, 1 PureRef) Board Mode was opened
// from, which Switch Mode (K) goes back to.
static int gModeBeforeBoard = 0;
static int gMode = 0, gPanelLeft = 0, gMulti = 1, gMultiA = 0, gMultiB = 3, gBackGrey = 48;
// 3D Auto Track: Multiview goes to the surface being looked at (SurfaceDepth),
// not only the band; on unless switched off (build 233).
static int gAuto3D = 1;
// Symmetry: the cells centre left to right on the middle of the model along
// its X axis through the point looked at (SymmetryMid), not on the point
// itself (build 263); off unless switched on (build 364: from the side its
// middle was found at one angle and not the next, and the cells snapped).
static int gSymmetry = 0;
// The last view with an image the camera was snapped to (ActivateView), kept
// in display.txt across sessions: PureRef with Multiview off shows it while
// the camera is on no view (PanelSingleSlot). -1 none yet.
static int gLastSnapped = -1;
static void SaveDisplay();
static void LoadDisplay();
// The camera on any of the snapped views, with or without an image.
// The initial camera lookup and later settled rotations both update this.
static bool gCameraSnapped = false;
static int gCameraView = -1;  // the last settled snap, including views without a reference
// PureRef with Multiview off: the view its side arrows picked (-1 the empty
// add slot), shown until the camera next snaps to a view or the mode or
// Multiview changes; -2 none, the panel follows the camera.
static int gSinglePick = -2;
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

enum class ImageAdjustControl { None, Gamma, Saturation, ModelOpacity, Height, Width, X, Y, Turn };
static const char* const kImageAdjustPaths[] = {
	"JEF:Image Adjust:Gamma", "JEF:Image Adjust:Saturation", "JEF:Image Adjust:Model Opacity",
	"JEF:Image Adjust:Placement Debug:Height", "JEF:Image Adjust:Placement Debug:Width",
	"JEF:Image Adjust:Placement Debug:X", "JEF:Image Adjust:Placement Debug:Y", "JEF:Image Adjust:Placement Debug:Turn"
};
struct ImageAdjustPreview {
	ImageAdjustControl control = ImageAdjustControl::None;
	double value = 0;
	int view = -1;
	uint64_t project = 0;
	bool operator==(const ImageAdjustPreview&) const = default;
};
// Only ZBrush's drawing thread uses the preview. The ZScript callbacks
// still commit the settings and handle placement undo when the drag ends.
static ImageAdjustPreview gImageAdjustPreview;
static uintptr_t gImageAdjustItems[std::size(kImageAdjustPaths)] = {};

static double ImagePlacementValue(double value, double unit, bool turn, bool shift)
{
	if (shift)
		return std::max(-100000.0, std::min(100000.0, value));
	if (turn)
		return value - 360 * floor((value + 180) / 360);
	return std::max(0.1, std::min(10000.0, value)) / unit;
}

static int PreviewLevel(ImageAdjustControl control, int committed)
{
	return gImageAdjustPreview.control == control ? static_cast<int>(gImageAdjustPreview.value) : committed;
}

static void PreviewPlacement(OverlayState& st, int view)
{
	const auto& preview = gImageAdjustPreview;
	if (view < 0 || preview.view != view || preview.project != gReferenceProjectRevision)
		return;
	switch (preview.control) {
	case ImageAdjustControl::Height: st.imgSY = ImagePlacementValue(preview.value, 100, false, false); break;
	case ImageAdjustControl::Width: st.imgSX = ImagePlacementValue(preview.value, 100, false, false); break;
	case ImageAdjustControl::X: st.imgX = ImagePlacementValue(preview.value, 1, false, true); break;
	case ImageAdjustControl::Y: st.imgY = ImagePlacementValue(preview.value, 1, false, true); break;
	case ImageAdjustControl::Turn: st.imgRot = ImagePlacementValue(preview.value, 1, true, false); break;
	default: break;
	}
}
// Zoom Out, in percent: the panel's cells show the images this many times
// smaller than the canvas shows the model (Multiview slider, saved likewise).
static int gCellZoomOut = 200;
// Auto Persp: the Persp each mode last had (Classic, PureRef), restored when
// the mode changes. Build 229 set it on in PureRef and off in Classic each
// time, undoing Persp turned off by hand in PureRef.
static bool gPerspFor[2] = {false, true};
// Stable slot IDs: the original six views come first. CamView also snaps
// at 45-degree yaw and elevation intervals.
struct SnapView { const char* name; int pitch, yaw; };
static constexpr SnapView kSnapViews[] = {
	{"Front", 0, 0}, {"Back", 0, 180}, {"Left", 0, -90}, {"Right", 0, 90},
	{"Top", 90, 0}, {"Bottom", -90, 0},
	{"Front Right", 0, 45}, {"Back Right", 0, 135}, {"Back Left", 0, -135}, {"Front Left", 0, -45},
	{"Upper Front", 45, 0}, {"Upper Front Right", 45, 45}, {"Upper Right", 45, 90}, {"Upper Back Right", 45, 135},
	{"Upper Back", 45, 180}, {"Upper Back Left", 45, -135}, {"Upper Left", 45, -90}, {"Upper Front Left", 45, -45},
	{"Lower Front", -45, 0}, {"Lower Front Right", -45, 45}, {"Lower Right", -45, 90}, {"Lower Back Right", -45, 135},
	{"Lower Back", -45, 180}, {"Lower Back Left", -45, -135}, {"Lower Left", -45, -90}, {"Lower Front Left", -45, -45},
	{"Top Front Right", 90, 45}, {"Top Right", 90, 90}, {"Top Back Right", 90, 135}, {"Top Back", 90, 180},
	{"Top Back Left", 90, -135}, {"Top Left", 90, -90}, {"Top Front Left", 90, -45},
	{"Bottom Front Right", -90, 45}, {"Bottom Right", -90, 90}, {"Bottom Back Right", -90, 135}, {"Bottom Back", -90, 180},
	{"Bottom Back Left", -90, -135}, {"Bottom Left", -90, -90}, {"Bottom Front Left", -90, -45}
};
static constexpr int kAxisViewCount = 6, kDirectionViewCount = 26;
static constexpr int kDefaultView = static_cast<int>(std::size(kSnapViews)), kViewSlots = kDefaultView + 1;
static constexpr int kReferencesPerView = 6;
static bool gPanelBlank[kDefaultView] = {};
static std::atomic<int> gFitHoverSlot = -1;
static int gPanelFitSlot = -1, gPanelAddSlot = -1;
static bool gPanelFitRequested = false;
static bool gLoadImagesOpen = false, gLoadImagesDeferred = false;
static std::atomic<bool> gAutoFitCapturing{false};
static std::atomic<bool> gFitPointArmed{false};
struct FitPointSelection {
	int slot = -1, id = -1;
	uint64_t project = 0, signature = 0;
	double photoX = 0, photoY = 0, modelX = 0, modelY = 0;
	bool ready = false;
};
static FitPointSelection gFitPoint;  // protected by gOverlayLock

struct ReferenceFitBatch {
	int mode = -1, previousView = -1, lastSnapped = -1;
	bool persp[2] = {};
	int originalSelection[kDefaultView] = {};
	std::vector<std::pair<int, int>> targets;
	size_t next = 0;
};
static ReferenceFitBatch gFitBatch;
static std::wstring gFitSummary;
static int gFitSummaryView = -1;
static void ReopenLoadImages();

static bool ReferenceFitActive()
{
	return gPanelFitSlot >= 0 || gFitBatch.mode >= 0;
}

ZFUNC RSPanelFitView(char*, double, char*, int, char*, int, char**)
{
	if (!gPanelFitRequested)
		return -1;
	gPanelFitRequested = false;
	return static_cast<float>(gPanelFitSlot);
}

ZFUNC RSPanelAddView(char*, double, char*, int, char*, int, char**)
{
	return static_cast<float>(gPanelAddSlot);
}
// In ten-thousandths of the canvas width. Board keeps its original width.
// Preview changes are never written by a camera snap during the drag.
static constexpr int kDefaultPanelWidth = 3500, kMaxPanelWidth = 7000;
static std::atomic<int> gPureRefWidth{kDefaultPanelWidth}, gPanelPreview{0};
static constexpr int kPanelGrab = 7;  // inside the panel, clear of the arrows
static int PanelWidth(int canvas, int share)
{
	if (canvas <= 0) return 0;
	// Preserve space for the controls and the sculpt, even in a small window.
	const int minimum = std::min(232, canvas / 3);
	return std::clamp(static_cast<int>((static_cast<int64_t>(canvas) * share + 5000) / 10000),
		minimum, static_cast<int>((static_cast<int64_t>(canvas) * kMaxPanelWidth + 5000) / 10000));
}

// The part of the document ZBrush's canvas shows (overlay pixels, x1 and y1
// past the end): a document larger than ZBrush's view has its edges under
// ZBrush's interface. ZBrush's view rect (NativeLayout); empty until the
// first blit, which means the whole document.
static int gViewX0 = 0, gViewY0 = 0, gViewX1 = 0, gViewY1 = 0;
static bool gRedrawPending = false;

// Set the canvas add button's availability. Caller holds the overlay lock.
static void SetCameraSnapped(bool snapped)
{
	if (gCameraSnapped == snapped)
		return;
	gCameraSnapped = snapped;
	gRedrawPending = true;
}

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

// ZBrush's whole canvas (its view's inner rectangle), in overlay pixels from
// the document's top left, not cut to the document: wider than it where the
// document is narrower than the canvas (2027's larger window), inside it
// where it is zoomed in, off to a side where it is panned. From the blits
// (NativeLayout); empty until the first.
static int gCanvasDocX0 = 0, gCanvasDocY0 = 0, gCanvasDocX1 = 0, gCanvasDocY1 = 0;

// The panel in overlay pixels (PureRef, Board), at one side of ZBrush's
// canvas, a share of its width: against the canvas's edge whatever the
// document's size, aspect or zoom (builds before 356 put it against the
// document's edge, leaving a strip of canvas beside it when the document
// was narrower than the canvas).
static int PanelRect(int w, int h, int& x0, int& y0, int& pw, int& ph)
{
	int vx0, vy0, vx1, vy1;
	if (gCanvasDocX1 > gCanvasDocX0 && gCanvasDocY1 > gCanvasDocY0) {
		vx0 = gCanvasDocX0;
		vy0 = gCanvasDocY0;
		vx1 = gCanvasDocX1;
		vy1 = gCanvasDocY1;
	} else {
		ViewportRect(w, h, vx0, vy0, vx1, vy1);
	}
	const int preview = gPanelPreview.load();
	const int share = gMode == 1 ? (preview ? preview : gPureRefWidth.load()) : kDefaultPanelWidth;
	pw = PanelWidth(vx1 - vx0, share);
	x0 = gPanelLeft ? vx0 : vx1 - pw;
	y0 = vy0;
	ph = vy1 - vy0;
	return vx1 - vx0;
}

static RECT PanelEdge(int px, int py, int pw, int ph)
{
	const int start = gPanelLeft ? px + pw - std::min(kPanelGrab, pw) : px;
	return {start, py, start + std::min(kPanelGrab, pw), py + ph};
}

// The PureRef buttons share the same centred row for drawing and hit testing.
static const int kStepButton = 26, kStepGap = 4;
static const int kMultiButtonWidth = 108;
enum PanelControl { kPanelMulti, kPanelMinus, kPanelPlus, kPanelControlCount };
struct PanelToolbar {
	RECT bounds;
	RECT buttons[kPanelControlCount];
};

static PanelToolbar PureRefToolbar(int px, int py, int pw, int ph)
{
	const int widths[] = {kMultiButtonWidth, kStepButton, kStepButton};
	const int groupWidth = kMultiButtonWidth + 2 * (kStepButton + kStepGap);
	const int bottomMargin = 10;
	const double scale = std::clamp(std::min(pw / static_cast<double>(groupWidth + 2 * kStepGap),
		ph / static_cast<double>(kStepButton + bottomMargin)), 0.0, 1.0);
	const auto scaled = [scale](int length) { return static_cast<int>(std::lround(length * scale)); };
	const int left = px + (pw - scaled(groupWidth)) / 2;
	const int bottom = py + ph - scaled(bottomMargin);
	const int top = bottom - scaled(kStepButton);
	PanelToolbar bar = {{left, top, left + scaled(groupWidth), bottom}, {}};
	int offset = 0;
	for (int i = 0; i < kPanelControlCount; ++i) {
		bar.buttons[i] = {left + scaled(offset), top, left + scaled(offset + widths[i]), bottom};
		offset += widths[i] + kStepGap;
	}
	return bar;
}

// Multiview is orange when on and grey when off.
static const std::vector<Level>& MultiButtonImage(bool on)
{
	static std::vector<Level> img[2];
	std::vector<Level>& out = img[on];
	if (!out.empty())
		return out;
	const int w = kMultiButtonWidth, h = kStepButton;
	BITMAPINFO bi = {};
	bi.bmiHeader.biSize = sizeof bi.bmiHeader;
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = -h;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	void* bits = nullptr;
	HDC dc = CreateCompatibleDC(nullptr);
	HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
	Level l;
	l.w = w;
	l.h = h;
	if (dc && bmp && bits) {
		HGDIOBJ oldBmp = SelectObject(dc, bmp);
		auto fill = [&](int a, int b, int c, int d, COLORREF col) {
			RECT r = {a, b, c, d};
			HBRUSH br = CreateSolidBrush(col);
			FillRect(dc, &r, br);
			DeleteObject(br);
		};
		const COLORREF orange = RGB(236, 142, 36), grey = RGB(138, 138, 138);
		fill(0, 0, w, h, RGB(90, 90, 90));  // border
		fill(1, 1, w - 1, h - 1, RGB(38, 38, 38));
		const int ix0 = 9, ix1 = 25, iy0 = 6, iy1 = h - 6;
		if (on) {
			const int mid = (iy0 + iy1) / 2;
			fill(ix0, iy0, ix1, mid - 1, orange);
			fill(ix0, mid + 1, ix1, iy1, orange);
		} else {
			fill(ix0, iy0, ix1, iy1, grey);
		}
		HFONT font = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
		HGDIOBJ oldFont = SelectObject(dc, font);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, on ? orange : grey);
		RECT t = {ix1 + 8, 0, w - 6, h};
		DrawTextW(dc, L"Multiview", -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
		SelectObject(dc, oldFont);
		DeleteObject(font);
		GdiFlush();
		const uint32_t* p = static_cast<const uint32_t*>(bits);
		l.px.resize(static_cast<size_t>(w) * h);
		for (size_t i = 0; i < l.px.size(); ++i)
			l.px[i] = p[i] | 0xFF000000u;  // GDI leaves alpha 0: the box is solid
		SelectObject(dc, oldBmp);
	} else {
		l.px.assign(static_cast<size_t>(w) * h, 0xFF262626u);
	}
	if (bmp)
		DeleteObject(bmp);
	if (dc)
		DeleteDC(dc);
	out.push_back(std::move(l));
	return out;
}

// The arrow order is independent of the saved view IDs.
static constexpr int kPureRefViewOrder[] = {0, 6, 3, 7, 1, 8, 2, 9, 18, 19, 20, 21, 22, 23, 24, 25, 10, 11, 12, 13, 14, 15, 16, 17, 4, 5, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39};
static int StepViewWithImage(int current, int other, int direction);
static bool ViewHasImage(int s);
static int ReferenceCount(int slot);

// The arrows either side of each of Multiview's two images (cell 0 upper,
// 1 lower; side 0 left, 1 right), at the image's middle height, inside the
// panel's edge. With Multiview off, cell 0's arrows sit at the middle of
// the panel's one image.
static const int kArrowW = 26, kArrowH = 44, kArrowInset = 8;
static int ArrowCells() { return gMulti ? 2 : 1; }
static void ArrowRect(int px, int py, int pw, int ph, int cell, int side, int& x0, int& y0, int& x1, int& y1)
{
	const int hh = ph / 2;
	const int cy = !gMulti ? py + ph / 2 : cell == 0 ? py + hh / 2 : py + hh + (ph - hh) / 2;
	x0 = side == 0 ? px + kArrowInset : px + pw - kArrowInset - kArrowW;
	x1 = x0 + kArrowW;
	y0 = cy - kArrowH / 2;
	y1 = y0 + kArrowH;
}

// Its looks: the panel buttons' box with an orange triangle pointing left or
// right; grey when no view has an image (nothing to cycle: the arrows are
// off). With only one image it steps to an empty view, so it stays orange.
static bool AnyViewHasImage()
{
	for (int s = 0; s < kDefaultView; ++s)
		if (ViewHasImage(s))
			return true;
	return false;
}
static const std::vector<Level>& ArrowImage(int side, bool enabled, bool vertical = false)
{
	static std::vector<Level> img[2][2][2];
	std::vector<Level>& out = img[vertical][enabled][side];
	if (!out.empty())
		return out;
	Level l;
	l.w = kArrowW;
	l.h = kArrowH;
	l.px.assign(static_cast<size_t>(kArrowW) * kArrowH, 0xFF5A5A5Au);  // border
	for (int y = 1; y < kArrowH - 1; ++y)
		for (int x = 1; x < kArrowW - 1; ++x)
			l.px[static_cast<size_t>(y) * kArrowW + x] = 0xFF262626u;
	const uint32_t col = enabled ? 0xFFEC8E24u : 0xFF6E6E6Eu;
	// A triangle 10 wide, 18 high, centred: its point at the side it points to.
	const int tw = 10, th = 18, tx0 = (kArrowW - tw) / 2, ty0 = (kArrowH - th) / 2;
	for (int y = 0; y < th; ++y) {
		const int half = th / 2, reach = (half - abs(y - half + (y >= half ? 1 : 0))) * tw / half;
		for (int x = 0; x < reach && x < tw; ++x) {
			const int xx = side == 0 ? tx0 + tw - 1 - x : tx0 + x;
			l.px[static_cast<size_t>(ty0 + y) * kArrowW + xx] = col;
		}
	}
	if (vertical) {
		Level turned;
		turned.w = l.h;
		turned.h = l.w;
		turned.px.resize(l.px.size());
		for (int y = 0; y < l.h; ++y)
			for (int x = 0; x < l.w; ++x)
				turned.px[static_cast<size_t>(x) * turned.w + l.h - 1 - y] = l.px[static_cast<size_t>(y) * l.w + x];
		l = std::move(turned);
	}
	out.push_back(std::move(l));
	return out;
}

// The cells share the same layout for drawing and input. Only the vertical
// blank preview belongs to a named view, independent of the camera.
// Keep the stored camera slots. Profile labels follow the facing direction on screen.
static int PanelSingleSlot();
struct PanelPlace {
	int rect[4];
	int slot;
	bool namedBlank;
	bool image;
};

static int PureRefPlaces(int px, int py, int pw, int ph, PanelPlace (&places)[2])
{
	const int count = gMulti ? 2 : 1;
	const int slots[2] = {gMulti ? gMultiA : PanelSingleSlot(), gMultiB};
	for (int i = 0; i < count; ++i) {
		const int slot = slots[i];
		const bool blank = slot >= 0 && slot < kDefaultView && gPanelBlank[slot];
		const int top = py + (i ? ph / 2 : 0), bottom = py + (gMulti && !i ? ph / 2 : ph);
		places[i] = {{px, top, px + pw, bottom}, slot, blank, !blank && ViewHasImage(slot)};
	}
	return count;
}

// The add button is centred in an empty cell.
static const int kAddW = 190, kAddH = 30;
static void AddButtonRect(const int cell[4], int& x0, int& y0, int& x1, int& y1)
{
	x0 = (cell[0] + cell[2] - kAddW) / 2;
	y0 = (cell[1] + cell[3] - kAddH) / 2;
	x1 = x0 + kAddW;
	y1 = y0 + kAddH;
}

static const std::vector<Level>& PanelTextImage(std::vector<Level>& out, const wchar_t* text, int w, int h, bool enabled)
{
	if (!out.empty())
		return out;
	BITMAPINFO bi = {};
	bi.bmiHeader.biSize = sizeof bi.bmiHeader;
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = -h;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	void* bits = nullptr;
	HDC dc = CreateCompatibleDC(nullptr);
	HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
	Level l;
	l.w = w;
	l.h = h;
	if (dc && bmp && bits) {
		HGDIOBJ oldBmp = SelectObject(dc, bmp);
		auto fill = [&](int a, int b, int c, int d, COLORREF col) {
			RECT r = {a, b, c, d};
			HBRUSH br = CreateSolidBrush(col);
			FillRect(dc, &r, br);
			DeleteObject(br);
		};
		fill(0, 0, w, h, RGB(90, 90, 90));  // border
		fill(1, 1, w - 1, h - 1, RGB(38, 38, 38));
		HFONT font = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
		HGDIOBJ oldFont = SelectObject(dc, font);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, enabled ? RGB(236, 142, 36) : RGB(110, 110, 110));
		RECT t = {0, 0, w, h};
		DrawTextW(dc, text, -1, &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		SelectObject(dc, oldFont);
		DeleteObject(font);
		GdiFlush();
		const uint32_t* p = static_cast<const uint32_t*>(bits);
		l.px.resize(static_cast<size_t>(w) * h);
		for (size_t i = 0; i < l.px.size(); ++i)
			l.px[i] = p[i] | 0xFF000000u;  // GDI leaves alpha 0: the box is solid
		SelectObject(dc, oldBmp);
	} else {
		l.px.assign(static_cast<size_t>(w) * h, 0xFF262626u);
	}
	if (bmp)
		DeleteObject(bmp);
	if (dc)
		DeleteDC(dc);
	out.push_back(std::move(l));
	return out;
}

// Under a greyed Add to Current View, why (overlay pixels, and its looks: grey
// text on the panel's backing, drawn once with Windows' text).
static const std::vector<Level>& AddButtonImage(int slot, bool enabled)
{
	static std::vector<Level> img[kViewSlots][2];
	const std::wstring caption = slot < 0 ? L"Add to Current View" : std::wstring(L"Add to ") + Widen(kSnapViews[slot].name);
	return PanelTextImage(img[slot + 1][enabled], caption.c_str(), kAddW, kAddH, enabled);
}

static const int kReasonW = 260, kReasonH = 18, kReasonGap = 6;
static void ReasonRect(const int cell[4], int& x0, int& y0, int& x1, int& y1)
{
	int ax0, ay0, ax1, ay1;
	AddButtonRect(cell, ax0, ay0, ax1, ay1);
	x0 = (cell[0] + cell[2] - kReasonW) / 2;
	y0 = ay1 + kReasonGap;
	x1 = x0 + kReasonW;
	y1 = y0 + kReasonH;
}
static const std::vector<Level>& ReasonImage()
{
	static std::vector<Level> img;
	if (!img.empty())
		return img;
	const int w = kReasonW, h = kReasonH;
	BITMAPINFO bi = {};
	bi.bmiHeader.biSize = sizeof bi.bmiHeader;
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = -h;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	void* bits = nullptr;
	HDC dc = CreateCompatibleDC(nullptr);
	HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
	Level l;
	l.w = w;
	l.h = h;
	if (dc && bmp && bits) {
		HGDIOBJ oldBmp = SelectObject(dc, bmp);
		RECT r = {0, 0, w, h};
		HBRUSH br = CreateSolidBrush(RGB(24, 24, 24));  // the panel's backing
		FillRect(dc, &r, br);
		DeleteObject(br);
		HFONT font = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
		HGDIOBJ oldFont = SelectObject(dc, font);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, RGB(140, 140, 140));
		DrawTextW(dc, L"Snap to a view first (Front, Right, Top...)", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		SelectObject(dc, oldFont);
		DeleteObject(font);
		GdiFlush();
		const uint32_t* p = static_cast<const uint32_t*>(bits);
		l.px.resize(static_cast<size_t>(w) * h);
		for (size_t i = 0; i < l.px.size(); ++i)
			l.px[i] = p[i] | 0xFF000000u;
		SelectObject(dc, oldBmp);
	} else {
		l.px.assign(static_cast<size_t>(w) * h, 0xFF181818u);
	}
	if (bmp)
		DeleteObject(bmp);
	if (dc)
		DeleteDC(dc);
	img.push_back(std::move(l));
	return img;
}

// The occupied header centres Auto Fit, the name and trash as one row.
static const int kNameH = 26, kTopInset = 8;
static int NameWidth(int slot) { return slot < kAxisViewCount ? 72 : 128; }
struct ReferenceHeader {
	RECT name, fit, trash;
};

static ReferenceHeader HeaderRects(const PanelPlace& place)
{
	const int* r = place.rect;
	const int nameWidth = NameWidth(place.slot);
	const int width = nameWidth + (place.image ? 2 * (kStepGap + kStepButton) : 0);
	const int x = (r[0] + r[2] - width) / 2, y = r[1] + kTopInset;
	const int name = x + (place.image ? kStepButton + kStepGap : 0);
	const int trash = name + nameWidth + kStepGap;
	return {{name, y, name + nameWidth, y + kNameH}, {x, y, x + kStepButton, y + kNameH},
		{trash, y, trash + kStepButton, y + kNameH}};
}

static bool InRect(const RECT& r, double x, double y)
{
	return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

static const int kFitTipW = 72, kFitTipH = 20;
static RECT FitTipRect(const PanelPlace& place, const RECT& fit)
{
	const LONG edge = place.rect[0], right = std::max<LONG>(edge, place.rect[2] - kFitTipW);
	const LONG left = std::clamp((fit.left + fit.right - kFitTipW) / 2, edge, right);
	return {left, fit.bottom + 2, left + kFitTipW, fit.bottom + 2 + kFitTipH};
}

static const std::vector<Level>& FitButtonImage()
{
	static std::vector<Level> image;
	if (!image.empty())
		return image;
	const int n = kStepButton;
	Level l;
	l.w = l.h = n;
	l.px.assign(static_cast<size_t>(n) * n, 0xFF5A5A5Au);
	for (int y = 1; y < n - 1; ++y)
		for (int x = 1; x < n - 1; ++x) {
			const int dx = x - 10, dy = y - 10;
			const int radiusSquared = dx * dx + dy * dy;
			const bool lens = radiusSquared >= 18 && radiusSquared <= 40;
			const bool handle = x + y >= 28 && x + y <= 40 && std::abs(x - y) <= 1;
			l.px[static_cast<size_t>(y) * n + x] = lens || handle ? 0xFFEC8E24u : 0xFF262626u;
		}
	image.push_back(std::move(l));
	return image;
}

// Up/down cycle references within this view. The lower arrow clears the toolbar.
static bool ReferenceArrows(const int cell[4], const RECT& toolbar, RECT (&arrows)[2])
{
	const int w = kArrowH, h = kArrowW;
	const int left = (cell[0] + cell[2] - w) / 2;
	const int top = cell[1] + kTopInset + kNameH + kStepGap;
	const int bottom = std::min<LONG>(cell[3] - kArrowInset, toolbar.top - kStepGap);
	if (cell[2] - cell[0] < w || bottom - top < 2 * h + kStepGap)
		return false;
	arrows[0] = {left, top, left + w, top + h};
	arrows[1] = {left, bottom - h, left + w, bottom};
	return true;
}

// The name's looks: the panel buttons' box with the view's name in white.
static const std::vector<Level>& NameImage(int slot)
{
	static std::vector<Level> img[kDefaultView];
	std::vector<Level>& out = img[slot];
	if (!out.empty())
		return out;
	const int w = NameWidth(slot), h = kNameH;
	BITMAPINFO bi = {};
	bi.bmiHeader.biSize = sizeof bi.bmiHeader;
	bi.bmiHeader.biWidth = w;
	bi.bmiHeader.biHeight = -h;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	void* bits = nullptr;
	HDC dc = CreateCompatibleDC(nullptr);
	HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
	Level l;
	l.w = w;
	l.h = h;
	if (dc && bmp && bits) {
		HGDIOBJ oldBmp = SelectObject(dc, bmp);
		auto fill = [&](int a, int b, int c, int d, COLORREF col) {
			RECT r = {a, b, c, d};
			HBRUSH br = CreateSolidBrush(col);
			FillRect(dc, &r, br);
			DeleteObject(br);
		};
		fill(0, 0, w, h, RGB(90, 90, 90));  // border
		fill(1, 1, w - 1, h - 1, RGB(38, 38, 38));
		HFONT font = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
		HGDIOBJ oldFont = SelectObject(dc, font);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, RGB(230, 230, 230));
		RECT t = {0, 0, w, h};
		DrawTextA(dc, kSnapViews[slot].name, -1, &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		SelectObject(dc, oldFont);
		DeleteObject(font);
		GdiFlush();
		const uint32_t* p = static_cast<const uint32_t*>(bits);
		l.px.resize(static_cast<size_t>(w) * h);
		for (size_t i = 0; i < l.px.size(); ++i)
			l.px[i] = p[i] | 0xFF000000u;  // GDI leaves alpha 0: the box is solid
		SelectObject(dc, oldBmp);
	} else {
		l.px.assign(static_cast<size_t>(w) * h, 0xFF262626u);
	}
	if (bmp)
		DeleteObject(bmp);
	if (dc)
		DeleteDC(dc);
	out.push_back(std::move(l));
	return out;
}

// The trash can's looks: the minus and plus buttons' box with an orange can.
static const std::vector<Level>& TrashImage()
{
	static std::vector<Level> img;
	if (!img.empty())
		return img;
	const int n = kStepButton;
	Level l;
	l.w = l.h = n;
	l.px.assign(static_cast<size_t>(n) * n, 0xFF5A5A5Au);  // border
	auto fill = [&](int a, int b, int c, int d, uint32_t col) {
		for (int y = b; y < d; ++y)
			for (int x = a; x < c; ++x)
				l.px[static_cast<size_t>(y) * n + x] = col;
	};
	const uint32_t dark = 0xFF262626u, orange = 0xFFEC8E24u;
	fill(1, 1, n - 1, n - 1, dark);
	fill(11, 5, 15, 7, orange);   // handle
	fill(7, 7, 19, 9, orange);    // lid
	fill(8, 10, 18, 21, orange);  // can
	fill(10, 12, 11, 19, dark);   // its slits
	fill(15, 12, 16, 19, dark);
	img.push_back(std::move(l));
	return img;
}

// Minus and plus are grey when no view has an image.
static const std::vector<Level>& StepButtonImage(int which, bool enabled)
{
	static std::vector<Level> img[4];
	std::vector<Level>& out = img[(which ? 1 : 0) + (enabled ? 2 : 0)];
	if (!out.empty())
		return out;
	const int n = kStepButton;
	Level l;
	l.w = l.h = n;
	l.px.assign(static_cast<size_t>(n) * n, 0xFF5A5A5Au);  // border
	auto fill = [&](int a, int b, int c, int d, uint32_t col) {
		for (int y = b; y < d; ++y)
			for (int x = a; x < c; ++x)
				l.px[static_cast<size_t>(y) * n + x] = col;
	};
	fill(1, 1, n - 1, n - 1, 0xFF262626u);
	const uint32_t orange = enabled ? 0xFFEC8E24u : 0xFF6E6E6Eu;
	const int m = n / 2, arm = 6;
	fill(m - arm, m - 1, m + arm, m + 1, orange);
	if (which)
		fill(m - 1, m - arm, m + 1, m + arm, orange);
	out.push_back(std::move(l));
	return out;
}

static void MultiButtonOps(std::vector<DrawOp>& ops, int px, int py, int pw, int ph, bool hover);
static bool MultiButtonOn() { return gMode == 1; }

// Board Mode's images: each at (x, y), its top left, and shown s times its
// own size, in overlay pixels from the board's origin, which sits at
// (gBoardPanX, gBoardPanY) from the panel's top left. The board does not
// follow the camera: it is moved by dragging. Kept in board.txt ("pan x y",
// then "x y s w h path" a line) in the data folder. gOverlayLock guards it.
struct BoardItem {
	std::string path;  // UTF-8
	double x = 0, y = 0, s = 1;
	int w = 0, h = 0;  // the image's own size
};
static std::vector<BoardItem> gBoard;
// Where the board's origin sits (screen pixels from the board's top left),
// and its zoom (screen pixels per board pixel, the mouse wheel's).
static double gBoardPanX = 0, gBoardPanY = 0, gBoardZoom = 1;
static const double kBoardZoomMin = 0.05, kBoardZoomMax = 20;
static bool gBoardLoaded = false;
// A drag on the board: 1 an image (gBoardItem), 2 the board, 3 a click on an
// image's cross (only its release left to swallow), 4 an image's scale
// handle (Edit); gBoardButton the button's down message.
static int gBoardDrag = 0, gBoardItem = -1;
static WPARAM gBoardButton = 0;
static POINT gBoardDown = {};
static double gBoardStartX = 0, gBoardStartY = 0, gBoardStartS = 1;
// ZBrush's canvas widgets as the panel covers them (screen pixels; empty when
// they are on top): clicks there are the board's too.
static RECT gBoardWidgets = {};
// Edit: a cross at each image's top right takes it off the board. The board
// shows in a window of its own, gBoardWnd, over the panel's strip of ZBrush's
// window, or (widescreen) over all of it. The panel draws the images only
// while that window is not up.
static std::atomic<bool> gBoardEdit{false};
static bool gBoardWide = false;
static HWND gBoardWnd = nullptr;
static const int kBoardCross = 22, kBoardCrossIn = 6;  // the cross's square, and its inset from the corner
static const int kBoardBarHeight = 76;  // the bar along the bottom of the board's window

static bool BoardOn() { return gMode == 2; }
static bool BoardWindowUp() { return gBoardWnd && IsWindowVisible(gBoardWnd); }
static void BoardWindowSoon();

// Image b on screen, the board's origin (with its pan) at (ox, oy) and zoom z:
// its top left (x, y) and size.
static void BoardRectOf(const BoardItem& b, double ox, double oy, double z, double& x, double& y, double& w, double& h)
{
	x = ox + b.x * z;
	y = oy + b.y * z;
	w = b.w * b.s * z;
	h = b.h * b.s * z;
}

// Image b's cross, its square's top left (the same size at any zoom).
static void BoardCrossAt(const BoardItem& b, double ox, double oy, double z, double& cx, double& cy)
{
	double x, y, w, h;
	BoardRectOf(b, ox, oy, z, x, y, w, h);
	cx = x + w - kBoardCross - kBoardCrossIn;
	cy = y + kBoardCrossIn;
}

// Image b's scale handle in Edit, its square's top left: the bottom right
// corner, inset as the cross is.
static void BoardHandleAt(const BoardItem& b, double ox, double oy, double z, double& cx, double& cy)
{
	double x, y, w, h;
	BoardRectOf(b, ox, oy, z, x, y, w, h);
	cx = x + w - kBoardCross - kBoardCrossIn;
	cy = y + h - kBoardCross - kBoardCrossIn;
}

// Shows the board again: its window, else the panel. The window (a layered
// window, drawn whole each time) is asked once however often this is called
// before it draws: WM_RS_BOARDPAINT, posted to it.
static const UINT WM_RS_BOARDPAINT = WM_APP + 45;
static volatile LONG gBoardPaintAsked = 0;
static void BoardRedraw()
{
	if (BoardWindowUp()) {
		if (!InterlockedExchange(&gBoardPaintAsked, 1))
			PostMessageW(gBoardWnd, WM_RS_BOARDPAINT, 0, 0);
		return;
	}
	gRedrawPending = true;
	PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
}

// The board as you work on it is always the data folder's board.txt
// (BoardPath), as you left it when ZBrush closed. gBoardFile is the file it
// was last loaded from or saved to (Save Board / Load Board, or given to a
// ZBrush project when it was saved: "<project>.jefboard" in Boards), empty
// if none; that file changes only when saved again. A ZBrush project's link
// names it, so opening that project, or any incremented save of it, loads
// it as it was saved.
static std::wstring gBoardFile;
static bool gBoardFileRead = false;

static std::wstring BoardPath() { return jefstore::Settings() + L"board.txt"; }

static std::wstring LastBoardPath() { return jefstore::Settings() + L"last_board.txt"; }

static const std::wstring& BoardFile()
{
	if (!gBoardFileRead) {
		gBoardFileRead = true;
		if (FILE* f = jefstore::OpenRead(LastBoardPath())) {
			char buf[2048] = {0};
			buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
			fclose(f);
			buf[strcspn(buf, "\r\n")] = 0;
			const std::wstring w = jefstore::Expand(Widen(buf));
			if (!w.empty()) {
				const std::wstring managed = jefstore::BoardFor(w, false);
				if (jefstore::File(managed)) gBoardFile = managed;
				else if (jefstore::File(w)) gBoardFile = w;
			}
		}
	}
	gBoardFile = jefstore::Rebase(gBoardFile);
	return gBoardFile;
}

// The board's file is now file (empty: none), remembered for next time.
static void BoardFileIs(const std::wstring& file)
{
	gBoardFileRead = true;
	gBoardFile = file;
	jefstore::WriteFileSafe(LastBoardPath(), [&](FILE* f) { fputs(Utf8(jefstore::Portable(file)).c_str(), f); });
}

// Changed since it was last loaded or saved (images added, taken off,
// moved or scaled; not the pan or zoom). Kept in board.txt.
static bool gBoardChanged = false;
static uint64_t gBoardRevision = 0; // reject late restoration after edits or an explicit board open

// The board to path. The working copy (board.txt) also keeps gBoardChanged.
static bool SaveBoardTo(const std::wstring& path, bool working = false, bool replace = true)
{
	uint64_t bytes = 128;
	for (const BoardItem& b : gBoard) bytes += b.path.size() + 128;
	return jefstore::WriteFileSafe(path, [&](FILE* f) {
		fprintf(f, "pan %.3f %.3f %.6f\n", gBoardPanX, gBoardPanY, gBoardZoom);
		if (working)
			fprintf(f, "changed %d\n", gBoardChanged ? 1 : 0);
		for (const BoardItem& b : gBoard)
			fprintf(f, "%.3f %.3f %.6f %d %d %s\n", b.x, b.y, b.s, b.w, b.h, b.path.c_str());
	}, replace, bytes);
}

// Undo and Redo: the board's images as they were before each change (and
// after each undone one), up to 200, as PureRef keeps. gBoardCommitted is the
// board as of the last change; a change is any SaveBoard(true) that leaves
// it different (adding, taking off, moving, scaling, bringing to the top,
// importing). Loading or opening a board starts the history again.
static std::vector<std::vector<BoardItem>> gBoardUndo, gBoardRedo;
static std::vector<BoardItem> gBoardCommitted;
static const size_t kBoardUndoMax = 200;

static bool SameBoard(const std::vector<BoardItem>& a, const std::vector<BoardItem>& b)
{
	if (a.size() != b.size())
		return false;
	for (size_t i = 0; i < a.size(); ++i)
		if (a[i].path != b[i].path || a[i].x != b[i].x || a[i].y != b[i].y || a[i].s != b[i].s || a[i].w != b[i].w || a[i].h != b[i].h)
			return false;
	return true;
}

static void BoardHistoryReset()
{
	gBoardUndo.clear();
	gBoardRedo.clear();
	gBoardCommitted = gBoard;
}

static void SaveBoard(bool change = true)
{
	if (change) ++gBoardRevision;
	if (change && !SameBoard(gBoard, gBoardCommitted)) {
		gBoardUndo.push_back(gBoardCommitted);
		if (gBoardUndo.size() > kBoardUndoMax)
			gBoardUndo.erase(gBoardUndo.begin());
		gBoardRedo.clear();
		gBoardCommitted = gBoard;
	}
	gBoardChanged = gBoardChanged || change;
	SaveBoardTo(BoardPath(), true);
}

// The board from path (empty: an empty board), replacing the one open.
static void ReadBoardFrom(const std::wstring& path)
{
	gBoard.clear();
	gBoardCount = 0;
	gBoardPanX = gBoardPanY = 0;
	gBoardZoom = 1;
	gBoardDrag = 0;
	gBoardItem = -1;
	gBoardLoaded = true;
	gBoardChanged = false;
	BoardHistoryReset();
	FILE* f = path.empty() ? nullptr : jefstore::OpenRead(path);
	if (!f)
		return;
	char line[4096];
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		BoardItem b;
		int at = 0;
		double z = 1;
		int changed = 0;
		if (sscanf(line, "changed %d", &changed) == 1) {
			gBoardChanged = changed != 0;
			continue;
		}
		if (sscanf(line, "pan %lf %lf %lf", &gBoardPanX, &gBoardPanY, &z) >= 2) {
			gBoardZoom = z >= kBoardZoomMin && z <= kBoardZoomMax ? z : 1;  // no zoom before build 288
			continue;
		}
		if (sscanf(line, "%lf %lf %lf %d %d %n", &b.x, &b.y, &b.s, &b.w, &b.h, &at) >= 5 && at > 0 && line[at] && b.w > 0 && b.h > 0 && b.s > 0) {
			b.path = Utf8(jefstore::BoardImage(Widen(line + at)));
			gBoard.push_back(b);
		}
	}
	fclose(f);
	gBoardCount = static_cast<LONG>(gBoard.size());
	gBoardCommitted = gBoard;
}

static void BoardRedraw();

// Undo (redo false) or Redo the last change to the board's images. Caller
// holds gOverlayLock. False if there is none.
static bool BoardUndo(bool redo)
{
	std::vector<std::vector<BoardItem>>& from = redo ? gBoardRedo : gBoardUndo;
	std::vector<std::vector<BoardItem>>& to = redo ? gBoardUndo : gBoardRedo;
	if (from.empty())
		return false;
	to.push_back(gBoard);
	gBoard = from.back();
	from.pop_back();
	gBoardCommitted = gBoard;
	gBoardCount = static_cast<LONG>(gBoard.size());
	gBoardDrag = 0;
	gBoardItem = -1;
	gBoardChanged = true;
	++gBoardRevision;
	SaveBoardTo(BoardPath(), true);
	BoardRedraw();
	return true;
}

static void BoardOpen(const std::wstring& file);
static void ProjectLog(const char* what, const std::wstring& path);

// The board's first read in a ZBrush session. Changes not saved when ZBrush
// last closed are dropped, as any program drops what was not saved: the
// board starts as its file was last saved (empty if it has none).
static void LoadBoard()
{
	if (gBoardLoaded)
		return;
	// If there is no working copy yet, open the last saved board.
	if (!jefstore::File(BoardPath())) {
		const std::wstring file = BoardFile();
		ProjectLog("board: opening the last saved board:", file.empty() ? L"(none: empty)" : file);
		BoardOpen(file);
		return;
	}
	ReadBoardFrom(BoardPath());
	const std::wstring last = BoardFile();
	if (gBoardChanged || (!last.empty() && !jefstore::Under(last, jefstore::Boards()))) {
		ProjectLog("board: reopening saved board:", last.empty() ? L"(no file: empty)" : last);
		BoardOpen(last);
	}
}

// Loads the board in file (empty: a new, empty one, with no file) as it
// was saved there, as the board you work on.
static void BoardOpen(const std::wstring& file)
{
	++gBoardRevision;
	std::wstring managed = file.empty() ? file : jefstore::BoardFor(file, false);
	if (!managed.empty() && managed != file && !jefstore::File(managed)) {
		ReadBoardFrom(file);
		if (!jefstore::File(file) || !SaveBoardTo(managed, false, false))
			managed.clear(); // Never let a failed import redirect Save to the original.
	} else
		ReadBoardFrom(managed);
	BoardFileIs(managed);
	SaveBoard(false);
}

// A press on the board (left or middle button down at pt, the board's
// origin at screen point (ox, oy)): in Edit, a left press on an image's
// cross takes the image off, and one on its scale handle (bottom right)
// scales it, evenly; a left press on an image starts moving it (and
// brings it to the top); a left press off the images, or a middle press
// anywhere, starts moving across the board. Caller holds gOverlayLock.
static void BoardPress(WPARAM wp, POINT pt, double ox, double oy)
{
	LoadBoard();
	gBoardButton = wp;
	gBoardDown = pt;
	gBoardDrag = 2;
	gBoardStartX = gBoardPanX;
	gBoardStartY = gBoardPanY;
	if (wp != WM_LBUTTONDOWN || (GetAsyncKeyState(VK_MENU) & 0x8000))
		return;
	ox += gBoardPanX;
	oy += gBoardPanY;
	const double z = gBoardZoom;
	for (int i = static_cast<int>(gBoard.size()) - 1; i >= 0; --i) {
		const BoardItem b = gBoard[i];
		double cx, cy, hx, hy, x, y, w, h;
		BoardCrossAt(b, ox, oy, z, cx, cy);
		BoardHandleAt(b, ox, oy, z, hx, hy);
		BoardRectOf(b, ox, oy, z, x, y, w, h);
		if (gBoardEdit && pt.x >= hx && pt.y >= hy && pt.x < hx + kBoardCross && pt.y < hy + kBoardCross) {
			gBoard.erase(gBoard.begin() + i);
			gBoard.push_back(b);
			gBoardItem = static_cast<int>(gBoard.size()) - 1;
			gBoardStartS = b.s;
			gBoardDrag = 4;
			BoardRedraw();
			return;
		}
		if (gBoardEdit && pt.x >= cx && pt.y >= cy && pt.x < cx + kBoardCross && pt.y < cy + kBoardCross) {
			gBoard.erase(gBoard.begin() + i);
			gBoardCount = static_cast<LONG>(gBoard.size());
			SaveBoard();
			gBoardDrag = 3;
			BoardRedraw();
			return;
		}
		if (pt.x >= x && pt.y >= y && pt.x < x + w && pt.y < y + h) {
			gBoard.erase(gBoard.begin() + i);
			gBoard.push_back(b);
			gBoardItem = static_cast<int>(gBoard.size()) - 1;
			gBoardStartX = b.x;
			gBoardStartY = b.y;
			gBoardDrag = 1;
			BoardRedraw();
			return;
		}
	}
}

// The mouse at pt during a press on the board. Caller holds gOverlayLock.
static void BoardMove(POINT pt)
{
	const double dx = pt.x - gBoardDown.x, dy = pt.y - gBoardDown.y;
	if (gBoardDrag == 1 && gBoardItem >= 0 && gBoardItem < static_cast<int>(gBoard.size())) {
		// Images move in board pixels: the drag over the zoom.
		gBoard[gBoardItem].x = gBoardStartX + dx / gBoardZoom;
		gBoard[gBoardItem].y = gBoardStartY + dy / gBoardZoom;
	} else if (gBoardDrag == 4 && gBoardItem >= 0 && gBoardItem < static_cast<int>(gBoard.size())) {
		// Both ways at once, the top left kept: the drag along the image's
		// diagonal, as a share of the diagonal it had.
		BoardItem& b = gBoard[gBoardItem];
		const double w = b.w * gBoardStartS * gBoardZoom, h = b.h * gBoardStartS * gBoardZoom;
		const double t = (dx * w + dy * h) / (w * w + h * h);
		b.s = std::max(gBoardStartS * (1 + t), 16.0 / std::max(b.w, b.h));
	} else if (gBoardDrag == 2) {
		gBoardPanX = gBoardStartX + dx;
		gBoardPanY = gBoardStartY + dy;
	} else {
		return;
	}
	BoardRedraw();
}

// The mouse wheel at screen point pt (delta in WHEEL_DELTA steps, up zooms
// in), the board's origin at (ox, oy): zooms about the cursor, so the board
// point under it stays there. Caller holds gOverlayLock.
// The pan and zoom changed: written to board.txt a moment after they stop
// changing (the board window's timer), not on every step.
static bool gBoardViewDirty = false;
static DWORD gBoardViewAt = 0;

static void BoardViewChanged()
{
	gBoardViewDirty = true;
	gBoardViewAt = GetTickCount();
}

// The zoom to nz about screen point pt, the board's origin at (ox, oy).
// Caller holds gOverlayLock.
static void BoardZoomAbout(double nz, POINT pt, double ox, double oy, bool redraw = true)
{
	const double z = gBoardZoom;
	nz = std::max(kBoardZoomMin, std::min(kBoardZoomMax, nz));
	if (nz == z)
		return;
	const double bx = (pt.x - ox - gBoardPanX) / z, by = (pt.y - oy - gBoardPanY) / z;
	gBoardPanX = pt.x - ox - bx * nz;
	gBoardPanY = pt.y - oy - by * nz;
	gBoardZoom = nz;
	if (gBoardDrag == 2) {
		// A drag across the board goes on from here.
		gBoardDown = pt;
		gBoardStartX = gBoardPanX;
		gBoardStartY = gBoardPanY;
	}
	BoardViewChanged();
	if (redraw)
		BoardRedraw();
}

static void BoardWheel(int delta, POINT pt, double ox, double oy)
{
	LoadBoard();
	BoardZoomAbout(gBoardZoom * pow(1.15, delta / 120.0), pt, ox, oy);
	gBoardViewDirty = false;
	SaveBoard(false);  // the panel's wheel: no window timer to write it later
}

// In the board's window the wheel zooms smoothly: each notch moves the zoom
// it is heading for, and the board's own thread (BoardAnimThread) eases the
// zoom there, about the cursor, a frame each time the screen is redrawn. Not
// a timer on ZBrush's thread: build 308's log showed ZBrush holding its
// timer messages back 60 to 110 ms at a time, the stutter.
static double gBoardZoomGoal = 0;  // 0: not zooming
static POINT gBoardZoomPt = {};
static double gBoardZoomOx = 0, gBoardZoomOy = 0;
static double gBoardZoomTick = 0;  // NowMs of the last step

// Milliseconds, to a fraction (GetTickCount moves in 15.6 ms jumps: two
// steps in one jump measured 0 ms apart and the first barely moved).
static double NowMs()
{
	static LARGE_INTEGER freq = {};
	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return t.QuadPart * 1000.0 / freq.QuadPart;
}

// A zoom burst, timed for the log: when the hook saw the first notch, when
// the window got it, its first frame painted, and its frames.
static volatile LONGLONG gBoardWheelPostedUs = 0;  // set by the hook's thread
struct BoardZoomTiming {
	double posted = 0, got = 0, firstFrame = 0, lastFrame = 0, sumPaint = 0, maxPaint = 0, maxGap = 0;
	int frames = 0, notches = 0;
	bool on = false;
};
static BoardZoomTiming gBoardZoomTiming;

static bool BoardZoomStep();

// Caller holds gOverlayLock; the board's thread paints after.
static void BoardWheelSmooth(int delta, POINT pt, double ox, double oy)
{
	LoadBoard();
	const double from = gBoardZoomGoal > 0 ? gBoardZoomGoal : gBoardZoom;
	const double goal = std::max(kBoardZoomMin, std::min(kBoardZoomMax, from * pow(1.2, delta / 120.0)));
	const bool start = gBoardZoomGoal <= 0;
	gBoardZoomGoal = goal;
	gBoardZoomPt = pt;
	gBoardZoomOx = ox;
	gBoardZoomOy = oy;
	BoardZoomTiming& t = gBoardZoomTiming;
	if (start) {
		t = BoardZoomTiming();
		t.on = true;
		t.got = NowMs();
		t.posted = gBoardWheelPostedUs / 1000.0;
		// The first step now, as if a frame had gone by: no wait for the timer.
		gBoardZoomTick = t.got - 16;
		BoardZoomStep();
	}
	++t.notches;
}

// One step of the smooth zoom: true while it goes on.
static bool BoardZoomStep()
{
	if (gBoardZoomGoal <= 0)
		return false;
	const double now = NowMs();
	const double dt = std::max(1.0, std::min(100.0, now - gBoardZoomTick));
	gBoardZoomTick = now;
	const double z = gBoardZoom, ratio = gBoardZoomGoal / z;
	double nz = gBoardZoomGoal;
	if (fabs(log(ratio)) > 0.002)
		nz = z * pow(ratio, 1 - exp(-dt / 55.0));  // most of the way in about 0.1 s
	else
		gBoardZoomGoal = 0;
	BoardZoomAbout(nz, gBoardZoomPt, gBoardZoomOx, gBoardZoomOy, false);
	if (gBoardZoom == z)
		gBoardZoomGoal = 0;  // at a limit
	return gBoardZoomGoal > 0;
}

// F over the board: the view fitted round all its images, centred in an
// area w x h (the board's window above its bar). Caller holds gOverlayLock.
static void BoardFit(int w, int h)
{
	LoadBoard();
	if (gBoard.empty() || w < 20 || h < 20)
		return;
	double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
	for (const BoardItem& b : gBoard) {
		x0 = std::min(x0, b.x);
		y0 = std::min(y0, b.y);
		x1 = std::max(x1, b.x + b.w * b.s);
		y1 = std::max(y1, b.y + b.h * b.s);
	}
	const double bw = std::max(1.0, x1 - x0), bh = std::max(1.0, y1 - y0);
	const double z = std::max(kBoardZoomMin, std::min(kBoardZoomMax, std::min(w * 0.92 / bw, h * 0.92 / bh)));
	gBoardZoom = z;
	gBoardPanX = w * 0.5 - (x0 + x1) * 0.5 * z;
	gBoardPanY = h * 0.5 - (y0 + y1) * 0.5 * z;
	gBoardDrag = 0;
	gBoardZoomGoal = 0;
	SaveBoard(false);
	BoardRedraw();
}

// The press's button released. Caller holds gOverlayLock.
static void BoardRelease()
{
	if (gBoardDrag == 1 || gBoardDrag == 2 || gBoardDrag == 4)
		SaveBoard(gBoardDrag != 2);  // moving across the board is no change to it
	gBoardDrag = 0;
	gBoardItem = -1;
}

static bool CanvasAt(POINT screen);

// A mouse event in Board Mode on the panel (caller holds gOverlayLock), as
// BoardPress says. Returns true if ZBrush must not see it. Clicks where
// ZBrush has a menu over the panel stay ZBrush's. Only until the board's own
// window is up, which then has the mouse.
static bool BoardMouse(WPARAM wp, POINT pt)
{
	if (BoardWindowUp())
		return false;
	const OverlayState& st = gOverlay;
	switch (wp) {
	case WM_LBUTTONDOWN:
	case WM_MBUTTONDOWN: {
		if (gBoardDrag)
			return true;
		if (!st.visible || st.pixelsPerDoc <= 0 || !ZBrushInFront())
			return false;
		const int ow = static_cast<int>(st.docW * st.pixelsPerDoc + 0.5), oh = static_cast<int>(st.docH * st.pixelsPerDoc + 0.5);
		int px, py, pw, ph;
		PanelRect(ow, oh, px, py, pw, ph);
		const double mx = pt.x - st.screenX, my = pt.y - st.screenY;
		if (mx < px || my < py || mx >= px + pw || my >= py + ph)
			return false;
		const bool widgets = pt.x >= gBoardWidgets.left && pt.x < gBoardWidgets.right && pt.y >= gBoardWidgets.top && pt.y < gBoardWidgets.bottom;
		if (!widgets && !CanvasAt(pt))
			return false;
		BoardPress(wp, pt, st.screenX + px, st.screenY + py);
		return true;
	}
	case WM_MOUSEMOVE:
		if (gBoardDrag)
			BoardMove(pt);
		return false;  // the cursor still moves
	case WM_LBUTTONUP:
	case WM_MBUTTONUP: {
		const WPARAM down = wp == WM_LBUTTONUP ? WM_LBUTTONDOWN : WM_MBUTTONDOWN;
		if (!gBoardDrag || down != gBoardButton)
			return false;
		BoardRelease();
		return true;
	}
	}
	return false;
}

// The mouse wheel in Board Mode (caller holds gOverlayLock): over the board
// (its window, else the panel), it zooms the board about the cursor and
// ZBrush does not see it. Taken here because Windows sends the wheel to the
// window with the keyboard (ZBrush), not to the board under the cursor.
static void ProjectLog(const char* what, const std::wstring& path);

static bool BoardWheelHook(POINT hookPt, int delta)
{
	if (!delta || !ZBrushInFront())
		return false;
	// The cursor as this process sees it: the hook's point is in physical
	// screen pixels, which differ from ZBrush's window coordinates on a
	// scaled display (build 288 zoomed only over a shifted patch).
	POINT pt;
	if (!GetCursorPos(&pt))
		return false;
	static bool logged = false;
	if (!logged && (abs(pt.x - hookPt.x) > 2 || abs(pt.y - hookPt.y) > 2)) {
		logged = true;
		char line[160];
		sprintf_s(line, "board wheel: the hook's point %ld %ld is %ld %ld in ZBrush's coordinates", hookPt.x, hookPt.y, pt.x, pt.y);
		ProjectLog(line, L"");
	}
	if (BoardWindowUp()) {
		POINT o = {0, 0}, c = pt;
		RECT cr;
		if (WindowFromPoint(pt) != gBoardWnd || !ClientToScreen(gBoardWnd, &o) || !ScreenToClient(gBoardWnd, &c) || !GetClientRect(gBoardWnd, &cr))
			return false;
		if (c.y >= cr.bottom - kBoardBarHeight)
			return true;  // the bar: nothing to zoom, and not ZBrush's
		BoardWheel(delta, pt, o.x, o.y);
		return true;
	}
	const OverlayState& st = gOverlay;
	if (!st.visible || st.pixelsPerDoc <= 0)
		return false;
	int px, py, pw, ph;
	PanelRect(static_cast<int>(st.docW * st.pixelsPerDoc + 0.5), static_cast<int>(st.docH * st.pixelsPerDoc + 0.5), px, py, pw, ph);
	const double mx = pt.x - st.screenX, my = pt.y - st.screenY;
	if (mx < px || my < py || mx >= px + pw || my >= py + ph || !CanvasAt(pt))
		return false;
	BoardWheel(delta, pt, st.screenX + px, st.screenY + py);
	return true;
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
	const int gamma = PreviewLevel(ImageAdjustControl::Gamma, gGamma);
	const int saturation = PreviewLevel(ImageAdjustControl::Saturation, gSat);
	const bool adjust = gamma != 100 || saturation != 100;
	unsigned char gammaLut[256];
	for (int i = 0; i < 256; ++i)
		gammaLut[i] = static_cast<unsigned char>(255 * pow(i / 255.0, 100.0 / gamma) + 0.5);
	const int sat = saturation * 256 / 100;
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

static void MultiButtonOps(std::vector<DrawOp>& ops, int px, int py, int pw, int ph, bool hover)
{
	int x0, y0, x1, y1;
	const PanelToolbar bar = PureRefToolbar(px, py, pw, ph);
	const auto button = [&](const RECT& r, const std::vector<Level>& image) {
		ImageOp(ops, image, r.left, r.top, r.right - r.left, r.bottom - r.top, r.left, r.top, r.right, r.bottom, 255);
	};
	if (hover) {
		const bool stepEnabled = AnyViewHasImage();
		button(bar.buttons[kPanelMulti], MultiButtonImage(gMulti != 0));
		button(bar.buttons[kPanelMinus], StepButtonImage(0, stepEnabled));
		button(bar.buttons[kPanelPlus], StepButtonImage(1, stepEnabled));
	}
	PanelPlace places[2];
	const int count = PureRefPlaces(px, py, pw, ph, places);
	for (int i = 0; i < count; ++i) {
		const PanelPlace& place = places[i];
		if (!hover && !place.namedBlank)
			continue;
		const auto header = HeaderRects(place);
		if (place.image || place.namedBlank)
			button(header.name, NameImage(place.slot));
		if (place.image) {
			button(header.fit, FitButtonImage());
			button(header.trash, TrashImage());
		} else {
			AddButtonRect(place.rect, x0, y0, x1, y1);
			// With no model in Edit it opens Load References (no snap needed).
			button({x0, y0, x1, y1}, AddButtonImage(place.namedBlank ? place.slot : -1, place.namedBlank || gCameraSnapped || !gCamOk));
			if (!place.namedBlank && !gCameraSnapped && gCamOk) {
				ReasonRect(place.rect, x0, y0, x1, y1);
				button({x0, y0, x1, y1}, ReasonImage());
			}
		}
		RECT arrows[2];
		if (hover && (place.image || place.namedBlank) && ReferenceArrows(place.rect, bar.bounds, arrows))
			for (int side = 0; side < 2; ++side)
				button(arrows[side], ArrowImage(side, ReferenceCount(place.slot) > 0, true));
	}
	if (hover) {
		const bool arrowsOn = AnyViewHasImage();
		for (int cell = 0; cell < ArrowCells(); ++cell)
			for (int side = 0; side < 2; ++side) {
				ArrowRect(px, py, pw, ph, cell, side, x0, y0, x1, y1);
				button({x0, y0, x1, y1}, ArrowImage(side, arrowsOn));
			}
	}
	if (hover) {
		const int tip = gFitHoverSlot.load();
		for (int i = 0; i < count; ++i)
			if (places[i].image && places[i].slot == tip) {
				static std::vector<Level> tipImage;
				button(FitTipRect(places[i], HeaderRects(places[i]).fit),
					PanelTextImage(tipImage, L"Auto Fit", kFitTipW, kFitTipH, true));
			}
	}
}

// These panel controls stay solid when the reference beneath them fades.
struct PanelButtonSet {
	int n = 0;
	int r[20][4] = {};
};
static PanelButtonSet PanelButtons(int px, int py, int pw, int ph)
{
	PanelButtonSet b;
	if (gMode != 1)
		return b;
	const auto add = [&](const RECT& r) {
		int* a = b.r[b.n++];
		a[0] = r.left; a[1] = r.top; a[2] = r.right; a[3] = r.bottom;
	};
	const RECT bar = PureRefToolbar(px, py, pw, ph).bounds;
	add(bar);
	const auto edge = PanelEdge(px, py, pw, ph);
	add({gPanelLeft ? edge.right - 4 : edge.left, edge.top, gPanelLeft ? edge.right : edge.left + 4, edge.bottom});
	int x0, y0, x1, y1;
	for (int cell = 0; cell < ArrowCells(); ++cell)
		for (int side = 0; side < 2; ++side) {
			ArrowRect(px, py, pw, ph, cell, side, x0, y0, x1, y1);
			add({x0, y0, x1, y1});
		}
	PanelPlace places[2];
	const int count = PureRefPlaces(px, py, pw, ph, places);
	for (int i = 0; i < count; ++i) {
		const PanelPlace& place = places[i];
		const auto header = HeaderRects(place);
		if (place.image || place.namedBlank) {
			add(header.name);
			RECT arrows[2];
			if (ReferenceArrows(place.rect, bar, arrows))
				for (const RECT& arrow : arrows)
					add(arrow);
		}
		if (place.image) {
			add(header.fit);
			add(header.trash);
			if (place.slot == gFitHoverSlot.load())
				add(FitTipRect(place, header.fit));
		} else {
			AddButtonRect(place.rect, x0, y0, x1, y1);
			add({x0, y0, x1, y1});
			if (!place.namedBlank && !gCameraSnapped && gCamOk) {
				ReasonRect(place.rect, x0, y0, x1, y1);
				add({x0, y0, x1, y1});
			}
		}
	}
	return b;
}

static inline bool InPanelButton(const PanelButtonSet& b, int x, int y)
{
	for (int i = 0; i < b.n; ++i)
		if (x >= b.r[i][0] && x < b.r[i][2] && y >= b.r[i][1] && y < b.r[i][3])
			return true;
	return false;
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

// A view's image and reference placement for a PureRef cell.
struct PanelCell {
	const std::vector<Level>* levels = nullptr;
	double ix = 0, iy = 0, iw = 0, ih = 0, rot = 0;
};

static PanelCell PlanPanelCell(const OverlayState& st, int slot)
{
	PanelCell c;
	OverlayState vs;
	std::string path;
	if (slot < 0 || slot >= kDefaultView || gPanelBlank[slot] || !MultiviewLayout(slot, st, vs, path))
		return c;
	const std::vector<Level>* levels = LevelsFor(path);
	if (!levels || !ImageRectFor(vs, (*levels)[0].w, (*levels)[0].h, c.ix, c.iy, c.iw, c.ih))
		return c;
	c.levels = levels;
	c.rot = vs.imgRot;
	return c;
}

// The panel's cells show the images at Classic's scale (build 191: fitted
// into the cell they showed smaller), less Zoom Out (build 222: a fixed
// share of the canvas's zoom, so they still follow it). Build 193 zoomed them
// out past 2.5 image pixels a screen pixel, which lost the zoom: wrong,
// taken out.
static double PanelScale()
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
	// The document beside the panel (the panel may reach past its edge).
	if (gPanelLeft)
		vx0 = std::max(vx0, px + pw);
	else
		vx1 = std::min(vx1, px);
	if (vx1 - vx0 < 1 || vy1 - vy0 < 1)
		return;
	const double ox = x0 + cw * 0.5 - (vx0 + vx1) * 0.5 * s, oy = y0 + ch * 0.5 - (vy0 + vy1) * 0.5 * s;
	ImageOp(ops, *c.levels, ox + c.ix * s, oy + c.iy * s, c.iw * s, c.ih * s, x0, y0, x0 + cw, y0 + ch, 255, c.rot);
}

// Drawing steps for the board's images, the board's origin at (ox, oy),
// clipped to x0, y0, x1, y1; in Edit, each with its cross. LevelsFor's cache
// belongs to ZBrush's UI thread: called there only.
static void ProjectLog(const char* what, const std::wstring& path);

static void BoardOps(std::vector<DrawOp>& ops, const std::vector<BoardItem>& board, double ox, double oy, double z, bool edit, int x0, int y0, int x1,
	int y1)
{
	for (const BoardItem& b : board) {
		double x, y, bw, bh;
		BoardRectOf(b, ox, oy, z, x, y, bw, bh);
		if (x >= x1 || y >= y1 || x + bw <= x0 || y + bh <= y0)
			continue;
		if (const std::vector<Level>* lv = LevelsFor(b.path)) {
			ImageOp(ops, *lv, x, y, bw, bh, x0, y0, x1, y1, 255);
		} else {
			// Logged once a path, not every redraw.
			static std::string failed;
			if (failed != b.path) {
				failed = b.path;
				ProjectLog("board: could not load the image to draw it:", ResolveImage(b.path));
			}
		}
		if (!edit)
			continue;
		// A white X on red, 3 pixels thick.
		double cxd, cyd;
		BoardCrossAt(b, ox, oy, z, cxd, cyd);
		const int cx = static_cast<int>(floor(cxd)), cy = static_cast<int>(floor(cyd));
		auto box = [&](int ax, int ay, int bx, int by, uint32_t c) {
			FillOp(ops, std::max(ax, x0), std::max(ay, y0), std::min(bx, x1), std::min(by, y1), c);
		};
		box(cx, cy, cx + kBoardCross, cy + kBoardCross, 0xFFC03030u);
		for (int k = 5; k < kBoardCross - 5; ++k) {
			box(cx + k - 1, cy + k - 1, cx + k + 2, cy + k + 2, 0xFFFFFFFFu);
			box(cx + kBoardCross - k - 2, cy + k - 1, cx + kBoardCross - k + 1, cy + k + 2, 0xFFFFFFFFu);
		}
		// The scale handle: a white corner on blue, pointing out.
		BoardHandleAt(b, ox, oy, z, cxd, cyd);
		const int hx = static_cast<int>(floor(cxd)), hy = static_cast<int>(floor(cyd));
		box(hx, hy, hx + kBoardCross, hy + kBoardCross, 0xFF3070C0u);
		box(hx + kBoardCross - 7, hy + 5, hx + kBoardCross - 4, hy + kBoardCross - 4, 0xFFFFFFFFu);
		box(hx + 5, hy + kBoardCross - 7, hx + kBoardCross - 4, hy + kBoardCross - 4, 0xFFFFFFFFu);
	}
}

// gRefLayer's frame, in overlay pixels from the document's top left: Classic
// draws only on the document; PureRef and Board over ZBrush's whole canvas,
// as their panel sits against the canvas's edge (PanelRect), past the
// document's where it is narrower. w x h: the document at the zoom.
static int gRefX0 = 0, gRefY0 = 0;  // the frame's top left, as gRefLayer was last built
static void RefFrame(int w, int h, int& x0, int& y0, int& fw, int& fh)
{
	if (gMode != 0 && gCanvasDocX1 > gCanvasDocX0 && gCanvasDocY1 > gCanvasDocY0) {
		x0 = gCanvasDocX0;
		y0 = gCanvasDocY0;
		fw = gCanvasDocX1 - gCanvasDocX0;
		fh = gCanvasDocY1 - gCanvasDocY0;
	} else {
		x0 = y0 = 0;
		fw = w;
		fh = h;
	}
}

// Drawing steps moved by (dx, dy): laid out from the document's top left,
// run on a layer whose frame starts elsewhere.
static void ShiftOps(std::vector<DrawOp>& ops, int dx, int dy)
{
	for (DrawOp& o : ops) {
		o.x0 += dx;
		o.x1 += dx;
		o.y0 += dy;
		o.y1 += dy;
		o.ix += dx;
		o.iy += dy;
	}
}

// Builds gRefLayer (premultiplied, overlay pixels in RefFrame's frame): what
// shows over the empty canvas (Classic: the reference, transparent black
// elsewhere; PureRef: the background colour, and the panel, which
// ComposeRows shows over the model too). Returns false if the overlay is off.
static bool PanelHover(int ow, int oh, const OverlayState& st);
static int PanelFitHover(const OverlayState& st)
{
	if (gMode != 1)
		return -1;
	POINT pt;
	if (!GetCursorPos(&pt))
		return -1;
	const int w = static_cast<int>(st.docW * st.pixelsPerDoc + 0.5), h = static_cast<int>(st.docH * st.pixelsPerDoc + 0.5);
	int px, py, pw, ph;
	PanelRect(w, h, px, py, pw, ph);
	const int x = pt.x - st.screenX, y = pt.y - st.screenY;
	if (x < px || x >= px + pw || y < py || y >= py + ph)
		return -1;
	PanelPlace places[2];
	const int count = PureRefPlaces(px, py, pw, ph, places);
	for (int i = 0; i < count; ++i)
		if (places[i].image && InRect(HeaderRects(places[i]).fit, x, y) && CanvasAt(pt))
			return places[i].slot;
	return -1;
}
static int PanelSingleSlot();

static bool BuildRefLayer(const OverlayState& st)
{
	if (!st.visible || st.docW < 1 || st.docH < 1)
		return false;
	const int w = static_cast<int>(st.docW * st.pixelsPerDoc + 0.5);
	const int h = static_cast<int>(st.docH * st.pixelsPerDoc + 0.5);
	int fx0, fy0, fw, fh;
	RefFrame(w, h, fx0, fy0, fw, fh);
	if (!gRefLayer.Resize(fw, fh))
		return false;
	gRefX0 = fx0;
	gRefY0 = fy0;
	EnterCriticalSection(&gOverlayLock);
	const std::wstring image = gOverlayPath.empty() ? L"" : ResolveImage(gOverlayPath);
	LeaveCriticalSection(&gOverlayLock);
	const std::vector<Level>* levels = LevelsForResolvedPath(image);
	gImgW = levels ? (*levels)[0].w : 0;
	gImgH = levels ? (*levels)[0].h : 0;
	std::vector<DrawOp> ops;
	if (gMode == 2) {
		// Board: the panel, and its images over it, the last on top.
		const uint32_t g = static_cast<uint32_t>(gBackGrey & 255);
		FillOp(ops, fx0, fy0, fx0 + fw, fy0 + fh, 0xFF000000u | g << 16 | g << 8 | g);
		int px, py, pw, ph;
		PanelRect(w, h, px, py, pw, ph);
		FillOp(ops, px, py, px + pw, py + ph, 0xFF181818u);
		EnterCriticalSection(&gOverlayLock);
		LoadBoard();
		const std::vector<BoardItem> board = gBoard;
		const double panX = gBoardPanX, panY = gBoardPanY, zoom = gBoardZoom;
		const bool edit = gBoardEdit;
		LeaveCriticalSection(&gOverlayLock);
		// The board's window covers the panel once it is up (made from
		// ZBrush's message loop: not here, inside its blit).
		if (!gBoardWnd)
			BoardWindowSoon();
		if (!BoardWindowUp())
			BoardOps(ops, board, px + panX, py + panY, zoom, edit, px, py, px + pw, py + ph);
	} else if (gMode == 1) {
		const uint32_t g = static_cast<uint32_t>(gBackGrey & 255);
		FillOp(ops, fx0, fy0, fx0 + fw, fy0 + fh, 0xFF000000u | g << 16 | g << 8 | g);
		int px, py, pw, ph;
		PanelRect(w, h, px, py, pw, ph);
		if (gMulti) {
			// Each half draws the reference assigned by the camera or arrows.
			const int hh = ph / 2;
			// Both cells from one reading of the rotation: each read its own,
			// and a turn's step between them put the two at different angles
			// (build 217; one reading from build 218).
			gAxesHold = true;
			gAxesHeldSet = false;
			const PanelCell cells[2] = {PlanPanelCell(st, gMultiA), PlanPanelCell(st, gMultiB)};
			gAxesHold = false;
			const double s = PanelScale();
			DrawPanelCell(cells[0], s, w, h, px, py, pw, hh, ops);
			DrawPanelCell(cells[1], s, w, h, px, py + hh, pw, ph - hh, ops);
			FillOp(ops, px, py + hh - 1, px + pw, py + hh + 1, 0xFF505050u);
		} else {
			gAxesHold = true;
			gAxesHeldSet = false;
			const PanelCell cell = PlanPanelCell(st, PanelSingleSlot());
			gAxesHold = false;
			DrawPanelCell(cell, PanelScale(), w, h, px, py, pw, ph, ops);
		}
		// Share the controls' hover state. During a drag the controls hide,
		// but the orange edge follows the pointer until release.
		const bool hover = PanelHover(w, h, st);
		MultiButtonOps(ops, px, py, pw, ph, hover);
		const bool sizing = gPanelPreview.load() != 0;
		if (hover || sizing) {
			const int edge = gPanelLeft ? px + pw : px;
			const int grip = std::min(22, ph / 4), mid = py + ph / 2;
			FillOp(ops, edge - (gPanelLeft ? 2 : 0), py, edge + (gPanelLeft ? 0 : 2), py + ph,
				sizing ? 0xFFEC8E24u : 0xFF505050u);
			FillOp(ops, edge - (gPanelLeft ? 4 : 0), mid - grip, edge + (gPanelLeft ? 0 : 4), mid + grip,
				sizing ? 0xFFEC8E24u : 0xFF989898u);
		}
	} else {
		// For a PureRef or batch fit, keep the image dimensions available to
		// Auto Fit but show the clean canvas while it samples the model.
		FillOp(ops, 0, 0, w, h, 0);
		double x0, y0, dispW, dispH;
		if (!ReferenceFitActive() && levels && ImageRect(st, x0, y0, dispW, dispH))
			ImageOp(ops, *levels, x0, y0, dispW, dispH, 0, 0, w, h, st.alpha, st.imgRot);
	}
	if (fx0 || fy0)
		ShiftOps(ops, -fx0, -fy0);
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
// The overlay is on a stand-in camera (Overlay pressed with no model in Edit,
// or provisional references waiting): the first model camera that reads is
// adopted (AdoptModelCamera). The stand-in's scale, any positive value: with
// it, provisional references show fitted to the document.
static bool gAwaitModel = false;
static constexpr double kStandInScale = 100;

// A view's anchor scale taking over (its view snapped to): the ratio is
// ZBrush's scale over the anchor's, so it changes with the anchor now, not
// at the next blit. Left as it was, a snap that still counts as turning
// (FollowCamera) took the anchors' difference for a zoom and kept it in
// fix: Side shown 1.27 times too big after Front (its anchor 51.86, Front's
// 40.83) on one visit, right on the next. Call with the lock.
static void SetAnchorScale(double scale)
{
	if (!(scale > 0))
		return;
	if (gAnchorScale > 0 && gOverlay.ratio > 0)
		gOverlay.ratio *= gAnchorScale / scale;
	gAnchorScale = scale;
}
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
// Views: a reference image per snapped view (the first six in the Image Plane
// stored order Front, Back, left-facing, right-facing, Top, Bottom). Slot 6 is the plain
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

// ZBrush rotation codes keyed by the saved camera slot. Top and Bottom use
// the roll from Front. The profile captions are defined by kSnapViews.
static constexpr int kExtendedCode = 19683;
// Build 501 already recorded these 16 pole codes. Keep their values.
static constexpr int kPoleCode = kExtendedCode + kDirectionViewCount;
static constexpr std::array<int, kDefaultView> kViewCodes = [] {
	std::array<int, kDefaultView> codes = {16484, 3360, 10642, 9202, 7898, 11786};
	for (int slot = kAxisViewCount; slot < kDirectionViewCount; ++slot)
		codes[slot] = kExtendedCode + slot;
	for (int slot = kDirectionViewCount; slot < kDefaultView; ++slot) {
		const SnapView& view = kSnapViews[slot];
		codes[slot] = kPoleCode + (view.pitch < 0 ? 8 : 0) + (view.yaw / 45 + 8) % 8;
	}
	return codes;
}();

static std::array<double, 9> SnapMatrix(int pitch, int yaw)
{
	constexpr double radians = 3.14159265358979323846 / 180;
	const double cp = cos(pitch * radians), sp = sin(pitch * radians);
	const double cy = cos(yaw * radians), sy = sin(yaw * radians);
	return {cy, -sy * sp, sy * cp, 0, cp, sp, -sy, -cy * sp, cy * cp};
}

static const auto kSnapMatrices = [] {
	std::array<std::array<double, 9>, kDefaultView> matrices;
	for (int slot = 0; slot < kDefaultView; ++slot)
		matrices[slot] = SnapMatrix(kSnapViews[slot].pitch, kSnapViews[slot].yaw);
	return matrices;
}();

static const auto kPoleMatrices = [] {
	std::array<std::array<double, 9>, 16> matrices;
	for (int i = 0; i < 16; ++i)
		matrices[i] = SnapMatrix(i < 8 ? 90 : -90, (i % 8) * 45);
	return matrices;
}();

static void DecodeViewCode(int code, double (&raw)[9])
{
	if (code >= kPoleCode && code < kPoleCode + static_cast<int>(kPoleMatrices.size())) {
		std::copy(kPoleMatrices[code - kPoleCode].begin(), kPoleMatrices[code - kPoleCode].end(), raw);
		return;
    }
	if (code >= kExtendedCode + kAxisViewCount && code < kExtendedCode + kDirectionViewCount) {
		const auto& matrix = kSnapMatrices[code - kExtendedCode];
		std::copy(matrix.begin(), matrix.end(), raw);
		return;
    }
	for (double& value : raw) {
		value = code % 3 - 1;
		code /= 3;
	}
}

static int ViewSlotForCode(int code)
{
	for (int slot = 0; slot < kDefaultView; ++slot)
		if (code == kViewCodes[slot])
			return slot;
	if (code == kPoleCode || code == kPoleCode + 8)
		return code == kPoleCode ? 4 : 5;
	if (code < 0 || code >= kExtendedCode)  // Legacy codes hold nine base-three digits.
		return -1;
	double raw[9];
	DecodeViewCode(code, raw);
	// A pole on a 90-degree roll still uses the legacy packed matrix.
	// Map it to the same slot as the corresponding extended pole code.
	if (raw[2] == 0 && raw[8] == 0 && raw[5] != 0) {
		for (int i = 0; i < static_cast<int>(kPoleMatrices.size()); ++i) {
			bool same = true;
			for (int j = 0; j < 9; ++j)
				same = same && fabs(raw[j] - kPoleMatrices[i][j]) < 0.01;
			if (same) {
				for (int slot = kDirectionViewCount; slot < kDefaultView; ++slot)
					if (kViewCodes[slot] == kPoleCode + i)
						return slot;
				return i < 8 ? 4 : 5;
			}
		}
	}
	return -1;
}

struct View {
	bool used = false;
	double rx = 0, ry = 0, rz = 0, scale = 0, ax = 0, ay = 0;
	double imgSX = 1, imgSY = 1, imgX = 0, imgY = 0, imgRot = 0;  // Adjust Image
	// While an automatic fit is on screen, this is the placement on disk.
	std::optional<AdjustState> manualBeforeAutoFit;
	// Session history follows this reference when it moves into or out of its slot.
	std::vector<AdjustStep> undo, redo;
	AdjustState Placement() const { return {imgSX, imgSY, imgX, imgY, imgRot}; }
	void SetPlacement(const AdjustState& a) { imgSX = a.sx; imgSY = a.sy; imgX = a.x; imgY = a.y; imgRot = a.rot; }
	// The view's rotation matrices as read from ZBrush's memory (it keeps a
	// few copies, not all laid out alike), each packed by RotCode.
	std::vector<int> codes;
	std::string path;
	// Silhouette in image space: 0 not seen, 1 background, 2 model.
	std::vector<unsigned char> mask;
	int gw = 0, gh = 0;
	double cell = 0, u0 = 0, v0 = 0;
	// Added with no model in Edit: anchored to the stand-in camera
	// (kStandInScale, the document's middle) until a model's camera reads
	// (AdoptModelCamera). Saved as " p" before the path's '|'.
	bool provisional = false;
};
static View gViews[kViewSlots];

struct ReferenceSet {
	// The active entry's View lives in gViews so the camera, calibration and
	// rendering all use the same reference. Mask IDs survive order changes.
	int active = 0;
	std::vector<View> entries;
	std::vector<int> maskIds;
};
static ReferenceSet gReferences[kDefaultView];

static int ReferenceCount(int slot)
{
	return slot >= 0 && slot < kDefaultView ? static_cast<int>(gReferences[slot].entries.size()) : 0;
}

static View& ReferenceAt(int slot, int index)
{
	ReferenceSet& refs = gReferences[slot];
	return index == refs.active ? gViews[slot] : refs.entries[index];
}

static int StepViewWithImage(int current, int other, int direction)
{
	int cycle[std::size(kPureRefViewOrder) + 1], count = 0, index = -1;
	for (int slot : kPureRefViewOrder) {
		if (slot == other || !ViewHasImage(slot))
			continue;
		if (slot == current)
			index = count;
		cycle[count++] = slot;
	}
	// The add slot is independent of the views, even if they all have
	// images. Treat a legacy empty view as that slot when cycling.
	if (index < 0)
		index = count;
	cycle[count++] = -1;
	return cycle[(index + count + direction) % count];
}

ZFUNC RSViewCount(char*, double, char*, int, char*, int, char**)
{
	return static_cast<float>(kDefaultView);
}

// text: "slot axis" (0 pitch, 1 yaw), for the script's Auto Fit turn.
ZFUNC RSViewAngle(char* text, double, char*, int, char*, int, char**)
{
	int slot, axis;
	if (!text || sscanf(text, "%d %d", &slot, &axis) != 2 || slot < 0 || slot >= kDefaultView)
		return 0;
	return static_cast<float>(axis == 0 ? kSnapViews[slot].pitch : kSnapViews[slot].yaw);
}

ZFUNC RSViewOrder(char* text, double, char*, int, char*, int, char**)
{
	const int index = text ? atoi(text) : -1;
	return index >= 0 && index < kDefaultView ? static_cast<float>(kPureRefViewOrder[index]) : -1.0f;
}

static bool ViewHasImage(int s)
{
	return s >= 0 && s < kDefaultView && gViews[s].used;
}

static bool gViewsLoaded = false;
static int gActiveView = -1;
static bool gViewAway = true;

// Placement Debug edits the displayed view. Before a view has been snapped
// to, its values apply to the first view that has a reference.
static int ImageAdjustView()
{
	if (gActiveView >= 0 && gActiveView < kViewSlots && gViews[gActiveView].used)
		return gActiveView;
	for (int view = 0; view < kDefaultView; ++view)
		if (gViews[view].used)
			return view;
	return -1;
}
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
	if (!jefstore::File(path) && jefstore::File(folder + L"project.jref"))
		jefstore::CopyManaged(folder + L"project.jref", path);
	return path;
}

static std::wstring MaskPath(int i, int id)
{
	wchar_t name[32];
	// Keep the old anchor's on-disk mask ID reserved.
	i = i == kDefaultView ? kAxisViewCount : i >= kAxisViewCount ? i + 1 : i;
	// (view%d_mask.bin: before build 83, with the interface in it;
	// view%d_outline.bin: before build 204, with palettes and tooltips
	// refreshed into it)
	if (id == 0)
		swprintf(name, 32, L"view%d_shape.bin", i);
	else
		swprintf(name, 32, L"view%d_ref%d_shape.bin", i, id + 1);
	return ProjectFolder() + name;
}

static void WriteView(FILE* f, const View& v)
{
	std::string codes;
	for (int c : v.codes)
		codes += (codes.empty() ? "" : ",") + std::to_string(c);
	const auto a = v.manualBeforeAutoFit.value_or(v.Placement());
	fprintf(f, "%d %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %s %.6f%s|%s\n", v.used ? 1 : 0, v.rx, v.ry, v.rz, v.scale,
		v.ax, v.ay, a.sx, a.sy, a.x, a.y, codes.empty() ? "-1" : codes.c_str(), a.rot, v.provisional ? " p" : "",
		v.path.c_str());
}

static bool ReadView(const char* line, View& v)
{
	int used = 0;
	char codes[200] = {0};
	const int got = sscanf(line, "%d %lf %lf %lf %lf %lf %lf %lf %lf %lf %lf %199[-0-9,] %lf", &used, &v.rx, &v.ry, &v.rz, &v.scale,
		&v.ax, &v.ay, &v.imgSX, &v.imgSY, &v.imgX, &v.imgY, codes, &v.imgRot);
	if (got < 7)
		return false;
	v.manualBeforeAutoFit.reset();
	v.undo.clear();
	v.redo.clear();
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
	// " p" after the image's turn: still on the stand-in camera. Builds
	// before 491 read the turn and stop there.
	v.provisional = bar && bar - line >= 2 && bar[-1] == 'p' && bar[-2] == ' ';
	return true;
}

static void SaveViews()
{
	uint64_t bytes = 4096;
	for (int slot = 0; slot < kDefaultView; ++slot)
		for (int i = 0; i < ReferenceCount(slot); ++i) bytes += ReferenceAt(slot,i).path.size() + 512;
	jefstore::WriteFileSafe(ViewsPath(), [](FILE* f) {
		// Preserve the original six rows and legacy anchor row. New views use
		// tagged rows before their own reference sets.
		// Batch fitting may show another image temporarily. Save the user's
		// selection and all image placements even during that temporary switch.
		const auto activeForSave = [](int slot) {
			return gFitBatch.mode >= 0 ? gFitBatch.originalSelection[slot] : gReferences[slot].active;
		};
		for (int slot = 0; slot < kAxisViewCount; ++slot) {
			const int active = activeForSave(slot);
			WriteView(f, active < ReferenceCount(slot) ? ReferenceAt(slot, active) : gViews[slot]);
		}
		WriteView(f, gViews[kDefaultView]);
		for (int slot = 0; slot < kDefaultView; ++slot) {
			const ReferenceSet& refs = gReferences[slot];
			const int count = ReferenceCount(slot);
			const int active = activeForSave(slot);
			if (slot >= kAxisViewCount && (count || gViews[slot].used)) {
				fprintf(f, "view %d\n", slot);
				WriteView(f, count ? ReferenceAt(slot, active) : gViews[slot]);
			}
			if (!count)
				continue;
			fprintf(f, "references %d %d %d\n", slot, active, count);
			for (int i = 0; i < count; ++i) {
				fprintf(f, "%d\n", refs.maskIds[i]);
				if (i != active)
					WriteView(f, ReferenceAt(slot, i));
			}
		}
	}, true, bytes);
}

static int ActiveMaskId(int slot)
{
	return ReferenceCount(slot) ? gReferences[slot].maskIds[gReferences[slot].active] : 0;
}

static void SaveReferenceMask(const View& v, int slot, int id)
{
	const std::wstring path = MaskPath(slot, id);
	if (v.mask.empty()) {
		jefstore::Erase(path);
		return;
	}
	jefstore::WriteFileSafe(path, [&](FILE* f) {
		fprintf(f, "%d %d %.6f %.6f %.6f\n", v.gw, v.gh, v.cell, v.u0, v.v0);
		fwrite(v.mask.data(), 1, v.mask.size(), f);
	}, true, v.mask.size() + 128);
}

static void SaveMask(int slot)
{
	SaveReferenceMask(gViews[slot], slot, ActiveMaskId(slot));
}

static void LoadMask(View& v, int slot, int id)
{
	v.mask.clear();
	FILE* f = jefstore::OpenRead(MaskPath(slot, id));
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

static void ReadReferenceSets(FILE* f)
{
	char line[8192];
	while (fgets(line, sizeof(line), f)) {
		int slot, active, count;
		if (sscanf(line, "view %d", &slot) == 1 && slot >= kAxisViewCount && slot < kDefaultView) {
			if (!fgets(line, sizeof(line), f) || !ReadView(line, gViews[slot]))
                return;
			continue;
        }
		if (sscanf(line, "references %d %d %d", &slot, &active, &count) != 3 ||
				slot < 0 || slot >= kDefaultView || count < 1 || count > kReferencesPerView ||
				active < 0 || active >= count || !gViews[slot].used || gViews[slot].path.empty())
			break;
		ReferenceSet refs;
		refs.active = active;
		refs.entries.resize(count);
		for (int i = 0; i < count; ++i) {
			int id;
			if (!fgets(line, sizeof(line), f) || sscanf(line, "%d", &id) != 1 || id < 0 || id >= kReferencesPerView ||
					std::find(refs.maskIds.begin(), refs.maskIds.end(), id) != refs.maskIds.end())
				return;
			refs.maskIds.push_back(id);
			View& v = refs.entries[i];
			if (i != active && (!fgets(line, sizeof(line), f) || !ReadView(line, v) || !v.used || v.path.empty()))
				return;
		}
		gReferences[slot] = std::move(refs);
	}
}

static void LoadViews()
{
	if (gViewsLoaded)
		return;
	gViewsLoaded = true;
	if (FILE* f = jefstore::OpenRead(ViewsPath())) {
		char line[8192];
		for (int i = 0; i < kAxisViewCount && fgets(line, sizeof(line), f); ++i)
			ReadView(line, gViews[i]);
		if (fgets(line, sizeof(line), f))
			ReadView(line, gViews[kDefaultView]);
		ReadReferenceSets(f);
		for (int slot = 0; slot < kDefaultView; ++slot) {
			ReferenceSet& refs = gReferences[slot];
			if (gViews[slot].used && !gViews[slot].path.empty() && refs.entries.empty()) {
				refs.entries.resize(1);
				refs.maskIds.push_back(0);
			}
			for (int i = 0; i < ReferenceCount(slot); ++i)
				LoadMask(ReferenceAt(slot, i), slot, refs.maskIds[i]);
		}
		LoadMask(gViews[kDefaultView], kDefaultView, 0);
		fclose(f);
		// Adopt build 456's per-project copies once. Never remove the originals.
		bool migrated = false;
		auto adopt = [&](View& v) {
			if (!v.used || v.path.empty() || v.path.starts_with("@Jef\\")) return;
			const auto file = ResolveImage(v.path);
			if (!jefstore::Image(file)) return;
			const auto ref = jefstore::StoreImage(file);
			if (!ref.empty()) { v.path = Utf8(ref); migrated = true; }
		};
		for (int slot = 0; slot < kDefaultView; ++slot)
			for (int i = 0; i < ReferenceCount(slot); ++i) adopt(ReferenceAt(slot, i));
		adopt(gViews[kDefaultView]);
		if (migrated) SaveViews();
	} else {
		// First run with views: the plain anchor from anchor.txt and the
		// image from reference_path.txt.
		View& d = gViews[kDefaultView];
		if (FILE* a = jefstore::OpenRead(AnchorPath())) {
			d.used = fscanf(a, "%lf %lf %lf %lf %lf %lf", &d.scale, &d.ax, &d.ay, &d.rx, &d.ry, &d.rz) == 6 && d.scale > 0;
			fclose(a);
		}
		if (FILE* c = jefstore::OpenRead(ConfigPath())) {
			char buf[2048] = {0};
			buf[fread(buf, 1, sizeof(buf) - 1, c)] = 0;
			fclose(c);
			d.path = buf;
		}
	}
}

// Anchor or Load Image changed the plain anchor (the legacy anchor slot).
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
		d.path = Utf8(jefstore::BoardImage(Widen(imagePath)));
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
	jefstore::WriteFileSafe(ConfigPath(), [&](FILE* f) { fwrite(path.data(), 1, path.size(), f); });
}

static void ViewLog(const char* what, int slot)
{
	if (FILE* f = OpenLog()) {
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
	if (slot >= 0 && slot < kDefaultView && v.used) {
		// The settings read first: saving before they are would write the
		// defaults over them.
		LoadDisplay();
		if (gLastSnapped != slot) {
			gLastSnapped = slot;
			SaveDisplay();
		}
	}
	SetAnchorScale(v.scale);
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

// Show a stand-in reference before a model exists, or restore a reference
// already displayed before leaving its view. No silhouette is recorded
// until the proper view is snapped to. Call with the lock.
static void ShowViewAway(int slot)
{
	View& v = gViews[slot];
	gOverlayPath = v.path;
	WriteReferencePath(v.path);
	gRedrawPending = true;
	gActiveView = slot;
	gViewAway = true;
	gViewJob = 0;
	SetAnchorScale(v.scale);
	gOverlay.ax = v.ax;
	gOverlay.ay = v.ay;
	gOverlay.imgSX = v.imgSX;
	gOverlay.imgSY = v.imgSY;
	gOverlay.imgX = v.imgX;
	gOverlay.imgY = v.imgY;
	gOverlay.imgRot = v.imgRot;
	gOverlay.offX = gOverlay.offY = 0;
	gOverlay.fix = 1;
	ViewLog("shown away from its view", slot);
}

// Adjust Image finished a drag: the showing view keeps the image's new size
// and place. Caller holds the lock.
static AdjustState CanonicalAdjustment(const OverlayState& frame, const AdjustState& a)
{
	return {a.sx*frame.fix, a.sy*frame.fix,
		frame.ax+frame.fix*(frame.docW*.5+a.x-frame.ax-frame.offX)-frame.docW*.5,
		frame.ay+frame.fix*(frame.docH*.5+a.y-frame.ay-frame.offY)-frame.docH*.5, a.rot};
}

static bool AdjustFrameNeedsRebase()
{
	return !gViewAway && gOverlay.fix > 0 && (gOverlay.offX != 0 || gOverlay.offY != 0 || gOverlay.fix != 1);
}

// Store each step in the reference's snapped coordinates, so later pans and
// view switches do not move the placement that undo will restore.
static AdjustStep MakeAdjustStep(const View& view, const AdjustState& placement)
{
	return {AdjustFrameNeedsRebase() ? CanonicalAdjustment(gOverlay, placement) : placement, view.manualBeforeAutoFit};
}

static void AdjustRemember(const AdjustState& before)
{
	if (gActiveView < 0 || gActiveView >= kViewSlots) return;
	View& view = gViews[gActiveView];
	view.undo.push_back(MakeAdjustStep(view, before));
	if (view.undo.size() > 100) view.undo.erase(view.undo.begin());
	view.redo.clear();
}

static void StoreAdjustToView(bool automatic)
{
	if (gActiveView < 0 || gActiveView >= kViewSlots)
		return;
	// The displayed adjustment can include a temporary turn/pan frame.
	// Store it in the snapped view's frame, which ActivateView restores.
	// Rebase the live image to preserve every displayed pixel. History is
	// already stored in the snapped coordinates.
	if (AdjustFrameNeedsRebase()) {
		const auto frame=gOverlay;
		AdjustApply(CanonicalAdjustment(frame,AdjustNow()));
		gOverlay.offX=gOverlay.offY=0; gOverlay.fix=1;
		gRedrawPending=true;
		if(FILE* f=OpenLog()) {
			fprintf(f,"%lu image placement rebased to view %d: temporary offset %.3f %.3f scale %.6f; width %.6f height %.6f x %.3f y %.3f turn %.3f\n",
				GetTickCount(),gActiveView,frame.offX,frame.offY,frame.fix,gOverlay.imgSX,gOverlay.imgSY,gOverlay.imgX,gOverlay.imgY,gOverlay.imgRot);
			fclose(f);
		}
	}
	View& v = gViews[gActiveView];
	if (automatic && !v.manualBeforeAutoFit) v.manualBeforeAutoFit = v.Placement();
	v.SetPlacement(AdjustNow());
	ViewLog("adjusted", gActiveView);
}

static void SaveAdjustToView()
{
	if (gActiveView < 0 || gActiveView >= kViewSlots) return;
	StoreAdjustToView(false);
	gViews[gActiveView].manualBeforeAutoFit.reset();
	SaveViews();
}

static bool AdjustUndo(bool redo)
{
	if (gAdjustDrag || gActiveView < 0 || gActiveView >= kViewSlots) return false;
	View& view = gViews[gActiveView];
	auto& from = redo ? view.redo : view.undo;
	auto& to = redo ? view.undo : view.redo;
	if (from.empty()) return false;
	to.push_back(MakeAdjustStep(view, AdjustNow()));
	const auto step = from.back();
	from.pop_back();
	AdjustApply(step.placement);
	if (AdjustFrameNeedsRebase()) {
		gOverlay.offX = gOverlay.offY = 0;
		gOverlay.fix = 1;
	}
	StoreAdjustToView(false);
	view.manualBeforeAutoFit = step.manualBeforeAutoFit;
	SaveViews();
	return true;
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
	PreviewPlacement(out, slot);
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
// into the screen; the side view then showed the tail for the hand. A
// creature facing left in the Left image faces the
// Front camera this way.)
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
	// A top or bottom image recorded on a rolled snap keeps that framing.
	if (slot == 4 || slot == 5)
		for (int saved : gViews[slot].codes)
			if (const int recorded = ViewSlotForCode(saved); recorded >= 0 &&
					kSnapViews[recorded].pitch == kSnapViews[slot].pitch) {
				code = saved;
				break;
			}
	double raw[9], m[9];
	DecodeViewCode(code, raw);
	RotFix(raw, m);
	for (int c = 0; c < 3; ++c) {
		d[0][c] = m[c];
		d[1][c] = -m[3 + c];
		d[2][c] = m[6 + c];
	}
}

// PureRef with Multiview off: the view snapped to, if it has an image; on
// none, the last one snapped to (gLastSnapped, kept across sessions); before
// any, the reference assigned to the upper cell. Laid out from the camera
// as Multiview's cells are. 2023, build 374: the camera was on no view, and
// with Multiview off the panel was empty (it showed only the view snapped
// to).
static int PanelSingleSlot()
{
	if (gSinglePick != -2)
		return gSinglePick;
	if (gCameraView >= 0)
		return gCameraView;
	auto has = [](int s) { return s >= 0 && s < kDefaultView && gViews[s].used; };
	const int a = ActiveViewSlot();
	if (has(a))
		return a;
	if (has(gLastSnapped))
		return gLastSnapped;
	return has(gMultiA) ? gMultiA : -1;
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
// Read the actual projection bit before an operation that needs a flat view.
// -1 means the projection could not be verified.
static int ProjectionState()
{
	const auto& state = zbn::S();
	uint32_t flags = 0;
	return state.ok && state.projGlobal && zbn::Get(state.projGlobal + 16, flags) ? static_cast<int>(flags & 1) : -1;
}

ZFUNC RSProjectionState(char*, double, char*, int, char*, int, char**)
{
	return static_cast<float>(ProjectionState());
}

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
		gPerspFor[gMode != 0] = persp;
	if (persp != (lastPersp == 1) || lastPersp < 0 || (fabs(d0 - lastD0) > 0.01 && GetTickCount() - heldSince >= 1000)) {
		lastPersp = persp;
		lastD0 = d0;
		if (FILE* fl = OpenLog()) {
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
		// The document beside the panel (the panel may reach past its edge).
		if (gPanelLeft)
			vx0 = std::max(vx0, px + pw);
		else
			vx1 = std::min(vx1, px);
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
		// Held, and eased below, per cell's view: shared, two cells that read
		// the surface a little differently (one from the points, one from the
		// silhouettes, 10 units apart) each started from the other's, the
		// easing never settled and the cells shook (build 416: the lower cell
		// 15 px back and forth, 43 full redraws in 2 s).
		const int hs = slot >= 0 && slot < kViewSlots ? slot : kViewSlots;
		static double heldFrontOf[kViewSlots + 1] = {}, heldThickOf[kViewSlots + 1] = {};
		static bool haveHeldOf[kViewSlots + 1] = {};
		double& heldFront = heldFrontOf[hs];
		double& heldThick = heldThickOf[hs];
		bool& haveHeld = haveHeldOf[hs];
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
			static double easedFrontOf[kViewSlots + 1] = {}, easedThickOf[kViewSlots + 1] = {};
			static LARGE_INTEGER easedAtOf[kViewSlots + 1] = {};
			static bool startedOf[kViewSlots + 1] = {}, easingOf[kViewSlots + 1] = {};
			double& easedFront = easedFrontOf[hs];
			double& easedThick = easedThickOf[hs];
			LARGE_INTEGER& easedAt = easedAtOf[hs];
			bool& started = startedOf[hs];
			bool& easing = easingOf[hs];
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
			// the front cell on the face's middle, not on the cheek). As much
			// as the model's X runs along the camera's depth (the square of
			// its share there): from the front the screen shows where along X
			// the part is and nothing moves (build 360 moved an eye zoomed
			// into from the front to the bridge of the nose); from the side,
			// all the way; between, part way, so the cell glides as the
			// camera turns instead of jumping at 45 degrees (build 361).
			double mid;
			const double wSym = dc[2][0] * dc[2][0];
			if (gSymmetry && wSym > 0 && SymmetryMid(g, mid))
				g[0] += (mid - g[0]) * std::min(1.0, wSym);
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
			if (FILE* f = OpenLog()) {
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
			if (FILE* f = OpenLog()) {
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
	jefstore::WriteFileSafe(DisplayPath(), [](FILE* f) {
		// The 19th, 1: Symmetry as chosen since it went off by default (build 364).
		// The 20th: the last view snapped to (build 377).
		// The 21st: PureRef width as a share of the canvas (build 460).
		fprintf(f, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d 1 %d %d\n", gFitBatch.mode >= 0 ? gFitBatch.mode : gPanelFitSlot >= 0 ? 1 : gMode, gPanelLeft, gMulti, gMultiA, gMultiB, gBackGrey,
			gCells[0], gCells[1], gCells[2], gCells[3], gAuto3D, gGamma, gSat, gModelOpacity, gAutoPersp, gCellZoomOut, gSymmetry, gModeBeforeBoard,
			gLastSnapped, gPureRefWidth.load());
	});
}

static bool gDisplayLoaded = false;

static void LoadDisplay()
{
	if (gDisplayLoaded)
		return;
	gDisplayLoaded = true;
	gPureRefWidth = kDefaultPanelWidth;
	gPanelPreview = 0;
	if (FILE* f = jefstore::OpenRead(DisplayPath())) {
		int v[21] = {0, 0, 1, 0, 3, 48, 0, 3, 4, 1, 1, 100, 100, 75, 0, 200, 0, 0, 0, -1};
		const int n = fscanf(f, "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9],
			&v[10], &v[11], &v[12], &v[13], &v[14], &v[15], &v[16], &v[17], &v[18], &v[19], &v[20]);
		if (n >= 21 && v[20] > 0 && v[20] <= kMaxPanelWidth) gPureRefWidth = v[20];
		gModeBeforeBoard = n >= 18 && v[17] == 1 ? 1 : 0;  // build 297
		gLastSnapped = n >= 20 && v[19] >= 0 && v[19] < kDefaultView ? v[19] : -1;  // build 377
		gAuto3D = n < 11 || v[10] != 0;
		// Off by default (build 364): files from before it (no 19th value)
		// held it on by the old default, so they start with it off too.
		gSymmetry = n >= 19 && v[18] == 1 && v[16] != 0;  // build 263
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
				gCells[i] = v[6 + i] >= -1 && v[6 + i] < kDefaultView ? v[6 + i] : -1;
		if (n >= 6) {
			gMode = v[0] == 1 || v[0] == 2 ? v[0] : 0;
			gPanelLeft = v[1] != 0;
			gMulti = v[2] != 0;
			gMultiA = v[3] >= -1 && v[3] < kDefaultView ? v[3] : 0;
			gMultiB = v[4] >= -1 && v[4] < kDefaultView ? v[4] : 3;
			// 0 is none (as ZRSRestoreBackground reads it): builds to 404 saved
			// 0 when values.txt had no background, and the panel modes filled
			// the canvas black.
			gBackGrey = v[5] > 0 && v[5] < 256 ? v[5] : 48;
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
	if (FILE* f = OpenLog()) {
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
	if (FILE* f = OpenLog()) {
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
// and farthest points within 3 cells of the line). The line widens (2, 4, 8
// times) until it crosses the model: spans at least half the model's width
// at that height (every point that high, at any depth), so it met the far
// side and not only the near surface g is on. From the side the far side
// has few points (seen only at a slant), and a line that thin found them at
// one angle and not the next, the middle switching on and off as the camera
// turned (2023, build 362: 200 units, -208 to -10, in one frame). With none,
// the last middle found (a model's middle is one plane, the same at every
// height). False before any.
static bool SymmetryMid(const double g[3], double& mid)
{
	static double held = 0;
	static bool haveHeld = false;
	if (gCloud.empty())
		haveHeld = false;
	for (int widen = 1; widen <= 8; widen *= 2) {
		const double r = 3 * kCloudCell * widen;
		double lo = 1e30, hi = -1e30, slo = 1e30, shi = -1e30;
		int n = 0;
		for (const CloudPoint& c : gCloud) {
			if (fabs(c.p[1] - g[1]) > r)
				continue;
			slo = std::min(slo, static_cast<double>(c.p[0]));
			shi = std::max(shi, static_cast<double>(c.p[0]));
			if (fabs(c.p[2] - g[2]) > r)
				continue;
			lo = std::min(lo, static_cast<double>(c.p[0]));
			hi = std::max(hi, static_cast<double>(c.p[0]));
			++n;
		}
		if (n >= 2 && hi - lo >= 2 * kCloudCell && hi - lo >= 0.5 * (shi - slo)) {
			mid = held = (lo + hi) * 0.5;
			haveHeld = true;
			return true;
		}
	}
	if (!haveHeld)
		return false;
	mid = held;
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
		// The cells are laid out again by the blits as the camera turns
		// (NativeLayout watches the rotation): builds up to 396 asked for a
		// redraw here every pass of a turn, each a whole-canvas repaint.
	}
	// The points are only for 3D Auto Track (PureRef's cells, CloudDepth):
	// builds up to 393 read ZBrush's depth planes whole in every mode (up to
	// 18 ms a pass). Not with a mouse button down either (a stroke or a turn:
	// the frame comes after it).
	if (gMode != 1 || !gAuto3D || Dragging())
		return;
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
	// from, and frame<n>.bin, the half-size plane. Only while logging is on.
	if (!gTesting && LoggingOn()) {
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

// Preserve the base-three code for axis-aligned rotations. Extended codes
// identify the exact half-angle CamView snaps; a free turn returns -1.
static int RotCode(const double* m)
{
	int code = 0;
	bool axisAligned = true;
	for (int i = 8; i >= 0; --i) {
		const double r = floor(m[i] + 0.5);
		if (!std::isfinite(r) || fabs(m[i] - r) > 0.01 || r < -1 || r > 1) {
			axisAligned = false;
            break;
        }
		code = code * 3 + static_cast<int>(r) + 1;
    }
	if (axisAligned)
		return code;

	const auto matches = [m](const std::array<double, 9>& matrix) {
		for (int i = 0; i < 9; ++i)
			if (!(fabs(m[i] - matrix[i]) <= 0.01))
				return false;
		return true;
    };
	for (int slot = kAxisViewCount; slot < kDefaultView; ++slot)
		if (matches(kSnapMatrices[slot]))
			return kViewCodes[slot];
	for (int i = 0; i < static_cast<int>(kPoleMatrices.size()); ++i)
		if (matches(kPoleMatrices[i]))
			return kPoleCode + i;
	return -1;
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
// whether the rotation changed since the last call.
static std::vector<int> RotCodes(bool* changed)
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
	if (step || !gRotHave)
		gRotMovedSinceSettled = true;
	gRotHave = true;
	if (changed)
		*changed = step;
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

static int SnappedViewSlot(const std::vector<int>& codes)
{
	for (int code : codes) {
		const int slot = ViewSlotForCode(code);
		if (slot >= 0)
			return slot;
	}
	return -1;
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
	const std::vector<int> codes = RotCodes(&changed);
	// The add button follows the live camera even if ZRSShowCurrentView has
	// already handled this snap. Following a panel still waits for a new turn.
	SetCameraSnapped(SnappedViewSlot(codes) >= 0);
	const DWORD now = GetTickCount();
	static std::vector<int> lastCodes;
	// After settling, an easing that creeps on (too slowly to count as
	// moving) can still land on a view: that is looked up too.
	const bool landed = gRotMovedSinceSettled && gRotSettled && !Dragging() && !codes.empty() && codes != lastCodes;
	if (changed) {
		gRotChangedAt = now;
		gRotSettled = false;
		// Departure is remembered at once: a turn and snap can both finish
		// inside the settling time.
		gViewAway = true;
	} else if (landed || (!gRotSettled && now - gRotChangedAt >= 200)) {
		gRotSettled = true;
		if (gRotMovedSinceSettled) {
			lastCodes = codes;
			const int result = ViewTickCodes(codes);
			RotSettleHere();
			if (FILE* f = OpenLog()) {
				fprintf(f, "%lu rotation settled on code %d, result %d:", now, codes.empty() ? -1 : codes[0], result);
				for (int i = 0; i < 9; ++i)
					fprintf(f, " %.4f", gRotLast[i]);
				fprintf(f, "\n");
				fclose(f);
			}
			RequestPlacementLog("turn settled", 400);  // once the blits show the view
		}
	}
	LeaveCriticalSection(&gOverlayLock);
}

// Before distinct pole rolls existed, Top/Bottom could have been placed at
// any of those rolls. Show that saved reference at its recorded view until
// the user assigns a separate image to that roll.
static int ReferenceSlotForCodes(const std::vector<int>& codes)
{
	const int slot = SnappedViewSlot(codes);
	if (slot < kDirectionViewCount || ViewHasImage(slot))
		return slot;
	const int pole = kSnapViews[slot].pitch > 0 ? 4 : 5;
	if (ViewHasImage(pole) && std::any_of(gViews[pole].codes.begin(), gViews[pole].codes.end(),
			[slot](int code) { return ViewSlotForCode(code) == slot; }))
		return pole;
	return slot;
}

static bool AtView(const std::vector<int>& codes, int slot)
{
	return slot >= 0 && slot < kDefaultView && (SnappedViewSlot(codes) == slot || ReferenceSlotForCodes(codes) == slot);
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
			if (AngleDiff(a, 45 * floor(a / 45 + 0.5)) > 0.5)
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

// The upper cell follows the camera when it snaps. If the matching view is
// already lower, put the previous upper reference there instead.
// Caller holds the overlay lock.
static bool FollowSnappedPanel(int slot)
{
	if (slot < 0 || gMode != 1 || gPanelFitSlot >= 0)
		return false;
	gPanelBlank[slot] = false;
	gSinglePick = -2;  // a snap shows that view again
	if (!gMulti || gMultiA == slot)
		return false;
	if (gMultiB == slot)
		gMultiB = ViewHasImage(gMultiA) ? gMultiA : -1;
	gMultiA = slot;
	return true;
}

// RotCodes identify the snapped view and are empty while turned freely.
// Caller holds the overlay lock.
static int ViewTickCodes(const std::vector<int>& codes)
{
	LoadViews();
	const int snapped = ReferenceSlotForCodes(codes);
	const bool newSnap = gCameraView != snapped;
	gCameraView = snapped;
	if (newSnap) {
		gRedrawPending = true;
		if (FollowSnappedPanel(snapped))
			SaveDisplay();
	}
	if (codes.empty()) {
		gViewAway = true;  // turning freely leaves the reference as it is
		return -1;
	}
	const int slot = ViewHasImage(snapped) ? snapped : -1;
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
static int gShownMode = -1;
static bool gShownFitting = false;
static uint64_t gShownProjectRevision = 0;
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
// Off the document (the key covers only it), as the blit last saw: ZBrush's
// own there (its open menus, tooltip, Lightbox), client pixels, and the
// document's top left in client pixels. Under gKeyLock.
static std::vector<RECT> gLiveCovers;
static POINT gLiveDocAt = {0, 0};

// Has ZBrush put the canvas on screen again. ZBrush's window procedure answers
// WM_ERASEBKGND by blitting its window image (sub_1403FDBF0, ZWin_PaintBlit),
// so the rect is invalidated with an erase: the blit comes through the hook.
// While a dialog of ZBrush's is up ("Closing ZBrush?", a message box: ZBrush's
// window is disabled, or a dialog box of its thread is owned by it), ZBrush
// does not answer the erase with its image and Windows clears the canvas to
// white for a moment: the redraw waits (gCanvasDeferred) until the dialog
// has gone (the worker's loop looks every 30 ms).
static volatile LONG gCanvasDeferred = 0;
static SRWLOCK gCanvasInvalidateLock = SRWLOCK_INIT;
// Jef's script is in FileNameAsk (RSFileDialog 1 before it, 0 after): ZBrush
// is inside its file dialog whatever window class or thread that has (the
// canvas went white under it in 2025 with the window check alone, build 383).
static volatile LONG gFileDialog = 0;

static bool ZBrushDialogUp()
{
	if (!gZBrushWnd)
		return false;
	if (gFileDialog || gNativeModalActive)
		return true;
	if (!IsWindowEnabled(gZBrushWnd))
		return true;
	struct Find {
		static BOOL CALLBACK Proc(HWND w, LPARAM lp)
		{
			wchar_t cls[16] = {0};
			// Any standard dialog of ZBrush's thread, whatever owns it: the
			// file dialog Add to Current View opens is not owned by ZBrush's main
			// window, and the canvas went white under it (build 381). Jef's
			// own windows have classes of their own.
			if (IsWindowVisible(w) && GetClassNameW(w, cls, 16) && wcscmp(cls, L"#32770") == 0) {
				*reinterpret_cast<bool*>(lp) = true;
				return FALSE;
			}
			return TRUE;
		}
	};
	bool up = false;
	EnumThreadWindows(GetWindowThreadProcessId(gZBrushWnd, nullptr), Find::Proc, reinterpret_cast<LPARAM>(&up));
	return up;
}

// ---------------------------------------------------------------------------
// Timing: where Jef's time goes, ZBrush's thread (the blits) and the worker's
// steps, summed over 2 s and logged by the worker (PerfLog) for each 2 s in
// which ZBrush put anything on screen. Each slot: how many, total and longest.
// ---------------------------------------------------------------------------
enum PerfSlotId {
	kPerfBlitAll,      // a blit with the overlay on, start to end (a compose that gave up: until then)
	kPerfBlitPass,     // a blit Jef left alone (the real blit only)
	kPerfScreensaver,  // ZBrush's screensaver checked (NativeBlit, before composing)
	kPerfCompose,      // NativeCompose, all of it (SafeCompose): its parts below, and what lies between them
	kPerfWindow,       // the blit checked against ZBrush's window image
	kPerfFrame,        // NativeFrameNow: ZBrush's records for the blit
	kPerfPrep,         // the output buffer made ready
	kPerfLayout,       // NativeLayout, building the layer included
	kPerfLayer,        // BuildRefLayer (and the gizmo layer)
	kPerfRows,         // ComposeRows: the per-pixel work
	kPerfRealBlit,     // ZBrush's own blit of the composited pixels
	kPerfHotkeyItems,  // the hotkeys' items looked up again (every second)
	kPerfPass,         // a worker pass with the overlay on, all of it
	kPerfKeyCopy,      // CopyKeyShare
	kPerfRot,          // RotFollow
	kPerfDepthRead,    // NativeDepth
	kPerfViewJob,      // ViewJobStep
	kPerfRefresh,      // ViewRefreshStep
	kPerfDepthMap,     // DepthMapStep
	kPerfTrackWait,    // the worker waiting for the tracking lock
	kPerfSlots
};
static const char* const kPerfNames[kPerfSlots] = {"blit composed", "blit passed", "screensaver check", "compose total", "window check", "frame", "buffer", "layout", "layer built", "rows", "real blit",
	"hotkey items", "worker pass", "key copy", "rot follow", "depth read", "view job", "silhouette refresh", "depth map", "track lock wait"};
struct PerfSlot {
	volatile LONG64 total = 0, longest = 0;
	volatile LONG n = 0;
};
static PerfSlot gPerf[kPerfSlots];
static volatile LONG gPerfInvalidates = 0;  // InvalidateCanvas putting the whole canvas on screen again
static volatile LONG gPerfWidened = 0;      // blits of part of the canvas widened to all of it (the layer rebuilt)
static double gPerfTickMs = 0;

static LONG64 PerfNow()
{
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return t.QuadPart;
}

static void PerfAdd(int slot, LONG64 ticks)
{
	PerfSlot& p = gPerf[slot];
	InterlockedAdd64(&p.total, ticks);
	InterlockedIncrement(&p.n);
	for (LONG64 m = p.longest; ticks > m; m = p.longest)
		if (InterlockedCompareExchange64(&p.longest, ticks, m) == m)
			break;
}

struct PerfScope {
	int slot;
	LONG64 t0;
	explicit PerfScope(int s) : slot(s), t0(PerfNow()) {}
	~PerfScope() { PerfAdd(slot, PerfNow() - t0); }
};

static void ProjectLog(const char* what, const std::wstring& path);

// Why the whole canvas is put on screen again (InvalidateCanvas), counted for
// the timing log.
enum RepaintWhy {
	kRepaintDialog,       // a dialog closed, or one held it back
	kRepaintLayer,        // the reference layer rebuilt for a blit that showed only part of the canvas
	kRepaintWidgets,      // a menu opened or closed over the canvas widgets
	kRepaintAsked,        // a redraw asked for (WM_RS_REDRAW)
	kRepaintAdjust,       // Adjust Image's undo or its end
	kRepaintHover,        // the cursor onto or off PureRef's panel
	kRepaintStopped,      // the camera stopped moving
	kRepaintPending,      // the worker saw a redraw pending
	kRepaintRebuild,      // a layer rebuild waited for the tracking lock
	kRepaintStart,        // the overlay started
	kRepaintAutoFit,      // Auto Fit waiting for its framing
	kRepaintWhys
};
static const char* const kRepaintNames[kRepaintWhys] = {"dialog", "layer for part", "widgets", "asked", "adjust", "hover", "camera stopped",
	"pending", "rebuild waited", "start", "auto fit"};
static volatile LONG gRepaints[kRepaintWhys] = {};

// The worker, each pass: every 2 s, the sums since the last line (taken and
// cleared), logged if ZBrush blitted at all.
static void PerfLog(bool overlayOn)
{
	static LONG64 since = 0;
	const LONG64 now = PerfNow();
	if (!gPerfTickMs) {
		LARGE_INTEGER f;
		QueryPerformanceFrequency(&f);
		gPerfTickMs = 1000.0 / static_cast<double>(f.QuadPart);
		since = now;
		return;
	}
	const double spanMs = (now - since) * gPerfTickMs;
	if (spanMs < 2000)
		return;
	since = now;
	LONG n[kPerfSlots];
	LONG64 total[kPerfSlots], longest[kPerfSlots];
	for (int i = 0; i < kPerfSlots; ++i) {
		n[i] = InterlockedExchange(&gPerf[i].n, 0);
		total[i] = InterlockedExchange64(&gPerf[i].total, 0);
		longest[i] = InterlockedExchange64(&gPerf[i].longest, 0);
	}
	const LONG inval = InterlockedExchange(&gPerfInvalidates, 0);
	const LONG widened = InterlockedExchange(&gPerfWidened, 0);
	LONG whys[kRepaintWhys];
	for (int i = 0; i < kRepaintWhys; ++i)
		whys[i] = InterlockedExchange(&gRepaints[i], 0);
	if (!n[kPerfBlitAll] && !n[kPerfBlitPass])
		return;
	std::string line;
	char part[160];
	snprintf(part, sizeof part, "perf %.1f s, overlay %s, mode %d, canvas redrawn whole %ld times (", spanMs / 1000, overlayOn ? "on" : "off", gMode, inval);
	line = part;
	for (int i = 0; i < kRepaintWhys; ++i)
		if (whys[i]) {
			snprintf(part, sizeof part, "%s %ld, ", kRepaintNames[i], whys[i]);
			line += part;
		}
	snprintf(part, sizeof part, "), blits widened to the whole canvas %ld; ZBrush's thread busy in Jef %.1f%%:", widened,
		100 * (total[kPerfBlitAll] - total[kPerfRealBlit] + total[kPerfHotkeyItems]) * gPerfTickMs / spanMs);
	line += part;
	for (int i = 0; i < kPerfSlots; ++i) {
		if (!n[i])
			continue;
		const double t = total[i] * gPerfTickMs;
		snprintf(part, sizeof part, " %s %ld x avg %.2f max %.2f ms (%.0f ms);", kPerfNames[i], n[i], t / n[i], longest[i] * gPerfTickMs, t);
		line += part;
	}
	ProjectLog(line.c_str(), L"");
}

static void InvalidateCanvas(int why)
{
	if (!gZBrushWnd || gCanvasRect.right <= gCanvasRect.left || gCanvasRect.bottom <= gCanvasRect.top)
		return;
	AcquireSRWLockExclusive(&gCanvasInvalidateLock);
	if (ZBrushDialogUp()) {
		gCanvasDeferred = 1;
		ReleaseSRWLockExclusive(&gCanvasInvalidateLock);
		return;
	}
	gCanvasDeferred = 0;
	InterlockedIncrement(&gPerfInvalidates);
	if (why >= 0 && why < kRepaintWhys)
		InterlockedIncrement(&gRepaints[why]);
	// With erase: ZBrush blits the whole canvas only then. Build 382 left it
	// out and ZBrush re-blitted only its own patches, the panel stale between
	// them. The white canvas under a file dialog is the dialog check above.
	InvalidateRect(gZBrushWnd, &gCanvasRect, TRUE);
	ReleaseSRWLockExclusive(&gCanvasInvalidateLock);
}

// Finish pending paints while the owner is enabled and keep the existing
// canvas under the dialog.
static void BeginJefModal(HWND owner)
{
	AcquireSRWLockExclusive(&gCanvasInvalidateLock);
	gNativeModalActive = true;
	ReleaseSRWLockExclusive(&gCanvasInvalidateLock);
	if (gZBrushWnd)
		UpdateWindow(gZBrushWnd);
	if (owner)
		EnableWindow(owner, FALSE);
}

static void EndJefModal(HWND window, HWND owner)
{
	// Windows can return focus straight to the owner when the active dialog
	// is destroyed. Repaint work deferred during the dialog resumes as usual.
	if (owner)
		EnableWindow(owner, TRUE);
	if (IsWindow(window))
		DestroyWindow(window);
	gNativeModalActive = false;
}

// text "1" just before Jef's script opens a file dialog, "0" when it has
// closed. Before: a redraw already asked for (the mouse leaving the panel to
// press its button) is put on screen now, while ZBrush still answers it;
// left pending, the dialog's message loop painted it white. After: a redraw
// held while the dialog was up is done.
ZFUNC RSFileDialog(char* text, double, char*, int, char*, int, char**)
{
	const bool open = text && text[0] == '1';
	if (open) {
		AcquireSRWLockExclusive(&gCanvasInvalidateLock);
		gFileDialog = 1;
		ReleaseSRWLockExclusive(&gCanvasInvalidateLock);
		if (gZBrushWnd)
			UpdateWindow(gZBrushWnd);
	} else {
		gFileDialog = 0;
		if (gCanvasDeferred)
			InvalidateCanvas(kRepaintDialog);
	}
	return 1;
}

// The canvas itself (the model or the empty canvas, nothing of ZBrush's drawn
// over it) at a screen point, as the blits last showed it. Off the document
// (PureRef and Board, whose panel reaches past it): on the panel, where
// ZBrush had none of its own (an open menu, its tooltip, the Lightbox).
static bool CanvasAt(POINT screen)
{
	const int x = static_cast<int>(floor(screen.x - gOverlay.screenX)), y = static_cast<int>(floor(screen.y - gOverlay.screenY));
	AcquireSRWLockShared(&gKeyLock);
	bool on;
	if (x >= 0 && y >= 0 && x < gKeyLiveW && y < gKeyLiveH) {
		on = gKeyLive[static_cast<size_t>(y) * gKeyLiveW + x] != 128;
	} else {
		int px, py, pw, ph;
		PanelRect(gKeyLiveW, gKeyLiveH, px, py, pw, ph);
		on = gMode != 0 && x >= px && x < px + pw && y >= py && y < py + ph;
		const POINT c = {x + gLiveDocAt.x, y + gLiveDocAt.y};
		for (const RECT& r : gLiveCovers)
			on = on && !PtInRect(&r, c);
	}
	ReleaseSRWLockShared(&gKeyLock);
	return on;
}

static int KeyAt(POINT screen)
{
	const int x = static_cast<int>(floor(screen.x - gOverlay.screenX)), y = static_cast<int>(floor(screen.y - gOverlay.screenY));
	AcquireSRWLockShared(&gKeyLock);
	const int value = x >= 0 && y >= 0 && x < gKeyLiveW && y < gKeyLiveH ? gKeyLive[static_cast<size_t>(y) * gKeyLiveW + x] : -1;
	ReleaseSRWLockShared(&gKeyLock);
	return value;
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

// ZBrush's rotation as the last blit read it (NativeFollow, gOverlayLock).
static double gCamRotNow[9] = {};
static bool gCamRotHave = false;

// Any reference still on the stand-in camera. Caller holds gOverlayLock.
static bool AnyProvisional()
{
	for (int slot = 0; slot < kDefaultView; ++slot) {
		if (gViews[slot].used && gViews[slot].provisional)
			return true;
		for (int i = 0; i < ReferenceCount(slot); ++i)
			if (ReferenceAt(slot, i).used && ReferenceAt(slot, i).provisional)
				return true;
	}
	return false;
}

// The first model camera after the overlay was on the stand-in: references
// added meanwhile keep their size and place on screen, taking this camera as
// their anchor as if added now. They are not fitted to the model (a first
// cylinder says nothing about the reference's size): Auto Fit or the gizmo
// do that when asked. Caller holds gOverlayLock.
static void AdoptModelCamera(const double pos[3], const double sc[3])
{
	gAwaitModel = false;
	if (!(sc[0] > 0))
		return;
	int adopted = 0;
	auto adopt = [&](View& v) {
		if (!v.used || !v.provisional)
			return;
		v.scale = sc[0];
		v.ax = pos[0];
		v.ay = pos[1];
		v.provisional = false;
		++adopted;
	};
	for (int slot = 0; slot < kDefaultView; ++slot) {
		adopt(gViews[slot]);
		for (int i = 0; i < ReferenceCount(slot); ++i)
			adopt(ReferenceAt(slot, i));
	}
	// The showing image stays where it is: ratio 1 with the camera at its
	// anchor for an adopted one; a reference anchored before keeps its own.
	OverlayState& st = gOverlay;
	const bool shown = gActiveView >= 0 && gActiveView < kDefaultView && gViews[gActiveView].used && gViews[gActiveView].scale > 0;
	gAnchorScale = shown ? gViews[gActiveView].scale : sc[0];
	st.ratio = sc[0] / gAnchorScale;
	st.px = pos[0];
	st.py = pos[1];
	st.ax = shown ? gViews[gActiveView].ax : pos[0];
	st.ay = shown ? gViews[gActiveView].ay : pos[1];
	st.offX = st.offY = 0;
	st.fix = 1;
	if (adopted)
		SaveViews();
	gRedrawPending = true;
	if (FILE* f = OpenLog()) {
		fprintf(f, "%lu model camera adopted (scale %.4f at %.3f %.3f): %d reference(s) added without a model now follow it\n",
			GetTickCount(), sc[0], pos[0], pos[1], adopted);
		fclose(f);
	}
}

static void NativeFollow()
{
	double pos[3], sc[3], m[9];
	if (gTesting)
		return;
	gCamOk = zbn::Camera(pos, sc, m);
	if (gCamOk) {
		memcpy(gCamRotNow, m, sizeof gCamRotNow);
		gCamRotHave = true;
		if (gAwaitModel && gOverlay.visible)
			AdoptModelCamera(pos, sc);
		FollowCamera(pos, sc, m, Dragging(), GetTickCount());
	}
}

// What one blit needs from ZBrush, read once for it.
struct NativeFrame {
	zbn::ViewMap vm;
	zbn::Img shaded, depth;      // the composite: the frame being drawn
	float empty = 0;
	int ox = 0, oy = 0;          // the document's (0, 0), window pixels
	int ow = 0, oh = 0;          // the overlay (the document at the zoom)
	int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;  // the canvas showing it, window pixels
	int tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0;  // ZBrush's Thumbnail View, if shown (else empty)
	zbn::Img thumb;                          // its image, and the part of it shown there
	float thumbSrc[4] = {0, 0, 0, 0};
	int lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;  // ZBrush's Lightbox panel, while it shows (else empty)
	int ttx0 = 0, tty0 = 0, ttx1 = 0, tty1 = 0;  // ZBrush's tooltip, while it shows (else empty)
	// What the blit composites, window pixels: Classic the canvas showing the
	// document (cx); PureRef and Board all of ZBrush's canvas, as their panel
	// reaches its edge.
	int fx0 = 0, fy0 = 0, fx1 = 0, fy1 = 0;
	// ZBrush's open menus (dropped from its menu bar), window pixels: off the
	// document nothing tells them from the canvas but where ZBrush says they are.
	zbn::MenuRect menus[8] = {};
	int nMenus = 0;
	// Window pixel (x, y) is ZBrush's own on top of a panel off the document:
	// its Lightbox, tooltip or an open menu.
	bool ZBrushOver(int x, int y) const
	{
		if ((x >= lx0 && x < lx1 && y >= ly0 && y < ly1) || (x >= ttx0 && x < ttx1 && y >= tty0 && y < tty1))
			return true;
		for (int i = 0; i < nMenus; ++i)
			if (x >= menus[i].x0 && x < menus[i].x1 && y >= menus[i].y0 && y < menus[i].y1)
				return true;
		return false;
	}
	bool InDoc(int x, int y) const { return x >= ox && x < ox + ow && y >= oy && y < oy + oh; }
};

static bool NativeFrameNow(NativeFrame& f)
{
	if (!zbn::View(f.vm) || !zbn::Shaded(f.shaded) || !zbn::Depth(f.depth))
		return false;
	if (f.shaded.w != f.depth.w || f.shaded.h != f.depth.h || fabs(f.shaded.w - f.vm.docW) > 0.5 || fabs(f.shaded.h - f.vm.docH) > 0.5)
		return false;
	f.empty = zbn::EmptyIn(f.depth);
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
	if (!zbn::Lightbox(f.lx0, f.ly0, f.lx1, f.ly1))
		f.lx0 = f.ly0 = f.lx1 = f.ly1 = 0;
	if (!zbn::Tooltip(f.ttx0, f.tty0, f.ttx1, f.tty1))
		f.ttx0 = f.tty0 = f.ttx1 = f.tty1 = 0;
	f.nMenus = zbn::OpenMenus(f.menus, 8);
	if (gMode != 0) {
		f.fx0 = f.vm.vx0;
		f.fy0 = f.vm.vy0;
		f.fx1 = f.vm.vx1;
		f.fy1 = f.vm.vy1;
	} else {
		f.fx0 = f.cx0;
		f.fy0 = f.cy0;
		f.fx1 = f.cx1;
		f.fy1 = f.cy1;
	}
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
// rebuilt: set when the reference layer was built again for this blit.
static bool NativeLayout(const NativeFrame& f, OverlayState& st, bool& rebuilt)
{
	rebuilt = false;
	POINT org = {f.ox, f.oy};
	if (gZBrushWnd)
		ClientToScreen(gZBrushWnd, &org);
	EnterCriticalSection(&gOverlayLock);
	OverlayState& o = gOverlay;
	o.screenX = org.x;
	o.screenY = org.y;
	o.clientX = f.ox;
	o.clientY = f.oy;
	o.pixelsPerDoc = f.vm.zoom;
	o.docW = f.vm.docW;
	o.docH = f.vm.docH;
	gViewX0 = f.cx0 - f.ox;
	gViewY0 = f.cy0 - f.oy;
	gViewX1 = f.cx1 - f.ox;
	gViewY1 = f.cy1 - f.oy;
	gCanvasDocX0 = f.vm.vx0 - f.ox;
	gCanvasDocY0 = f.vm.vy0 - f.oy;
	gCanvasDocX1 = f.vm.vx1 - f.ox;
	gCanvasDocY1 = f.vm.vy1 - f.oy;
	gCanvasRect = {f.fx0, f.fy0, f.fx1, f.fy1};
	NativeFollow();
	st = o;
	if (gMode == 0)
		PreviewPlacement(st, gActiveView);
	const uint64_t projectRevision = gReferenceProjectRevision;
	const bool redraw = gRedrawPending;
	gRedrawPending = false;
	double rotNow[9];
	memcpy(rotNow, gCamRotNow, sizeof rotNow);
	const bool rotHave = gCamRotHave;
	LeaveCriticalSection(&gOverlayLock);
	if (!st.visible)
		return false;
	// PureRef's cells follow the rotation: the layer is built again once it
	// has turned since the last build, in the blit ZBrush makes anyway as it
	// turns. Builds up to 396 had the worker ask for that (gRedrawPending)
	// every 30 ms of a turn, each time with a whole-canvas repaint as well.
	static double builtRot[9] = {};
	bool turned = false;
	for (int k = 0; gMode == 1 && rotHave && k < 9; ++k)
		turned = turned || fabs(rotNow[k] - builtRot[k]) > 1e-4;
	// The canvas area too: the panel sits in it (PanelRect), and maximising
	// ZBrush's window changes it but not the document or its zoom, which
	// left the panel's strip where the smaller window had it (build 317).
	static RECT shownView = {}, shownCanvas = {};
	const RECT view = {gViewX0, gViewY0, gViewX1, gViewY1}, canvas = {gCanvasDocX0, gCanvasDocY0, gCanvasDocX1, gCanvasDocY1};
	const bool sameView = EqualRect(&view, &shownView) != 0 && EqualRect(&canvas, &shownCanvas) != 0;
	shownView = view;
	shownCanvas = canvas;
	// The layer as RefFrame would build it now (its frame changes with the
	// mode and with ZBrush's canvas).
	int rfx0, rfy0, rfw, rfh;
	RefFrame(f.ow, f.oh, rfx0, rfy0, rfw, rfh);
	const bool fitting = ReferenceFitActive();
	const bool layerFits = gShownProjectRevision == projectRevision && gShownMode == gMode && gShownFitting == fitting &&
		gRefLayer.w == rfw && gRefLayer.h == rfh && gRefX0 == rfx0 && gRefY0 == rfy0;
	if (!redraw && !turned && sameView && !gRebuildWanted && gShownSet && SameLayout(st, gShown) && layerFits)
		return true;
	if (gNativeModalActive && gShownSet && layerFits) {
		gRebuildWanted = true;
		return true;
	}
	// PureRef's panel reads the tracking data: built when the worker is not
	// in the middle of changing it, else the worker asks again once it is out.
	const bool needsTrack = gMode == 1;
	if (needsTrack && !TryEnterCriticalSection(&gTrackLock)) {
		gRebuildWanted = true;
		return gShownSet && layerFits;
	}
	gRebuildWanted = false;
	PerfScope layerTime(kPerfLayer);
	const bool built = BuildRefLayer(st);
	if (needsTrack)
		LeaveCriticalSection(&gTrackLock);
	if (!built)
		return false;
	memcpy(builtRot, rotNow, sizeof builtRot);
	gGizmoLayer.Free();
	if (gAdjust && gMode == 0 && !fitting && gGizmoLayer.Resize(f.ow, f.oh)) {
		memset(gGizmoLayer.bits, 0, static_cast<size_t>(f.ow) * f.oh * 4);
		std::vector<DrawOp> on;
		DrawGizmo(st, f.ow, f.oh, on);
		RunOps(gGizmoLayer, on);
	}
	gShown = st;
	gShownMode = gMode;
	gShownFitting = fitting;
	gShownProjectRevision = projectRevision;
	gShownSet = true;
	// The rest of the canvas shows the old layout: the blit puts all of it
	// on screen (NativeCompose).
	rebuilt = true;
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
// overlay of ow x oh window pixels. While the camera moves, only if the
// cursor was over the panel when the move began: rotating with the
// navigation head under the panel keeps it faded, while a zoom or pan that
// started elsewhere and sweeps the cursor over the panel leaves it solid.
static std::atomic<bool> gHoverAtMoveStart{false};

static bool PanelHover(int ow, int oh, const OverlayState& st)
{
	if (gMode != 1 || ow <= 0 || oh <= 0 || gNativeModalActive || gPanelPreview.load())
		return false;
	int px = 0, py = 0, pw = 0, ph = 0;
	PanelRect(ow, oh, px, py, pw, ph);
	POINT cur;
	GetCursorPos(&cur);
	const double cxo = cur.x - st.screenX, cyo = cur.y - st.screenY;
	const bool over = cxo >= px && cxo < px + pw && cyo >= py && cyo < py + ph;
	if (!CameraMoving()) {
		gHoverAtMoveStart = over;
		return over;
	}
	return over && gHoverAtMoveStart;
}

static void ProjectLog(const char* what, const std::wstring& path);

// ZBrush's canvas widgets at the canvas's top-right corner (the navigation
// head and the axis gizmo) lie inside this square of window pixels.
static const int kWidgetBox = 300;

// In the corner of ZBrush's canvas (its view), wherever the document is
// (2027's widgets sat beside a document narrower than the canvas).
static void WidgetBox(const NativeFrame& f, int& x0, int& y0, int& x1, int& y1)
{
	x1 = f.vm.vx1;
	y0 = f.vm.vy0;
	x0 = std::max(f.vm.vx0, x1 - kWidgetBox);
	y1 = std::min(f.vm.vy1, y0 + kWidgetBox);
}

// The widgets alone in their box, by the key the last composites recorded: no
// long run of what ZBrush draws over the canvas (128) along the box's left
// or bottom edge. The widgets sit against the canvas's top and right edges
// (as does ZBrush's thin frame line, which only crosses the left and bottom
// edges as a pixel or two). A menu or popup open over the box is far wider
// and taller than they are, so it crosses the left or bottom edge, and then
// stays on top. ZBrush's tooltip (where ZBrush says it is) is not a menu:
// hovering a button whose tooltip crosses the box left the widgets on top of
// the panel. Takes gKeyLock held.
static bool WidgetsAlone(const NativeFrame& f)
{
	int x0, y0, x1, y1;
	WidgetBox(f, x0, y0, x1, y1);
	if (x1 - x0 < 32 || y1 - y0 < 32 || gKeyLiveW != f.ow || gKeyLiveH != f.oh)
		return false;
	// On the document by the key; off it (the key covers only the document)
	// where ZBrush says its Lightbox or an open menu is. Its tooltip is not a
	// menu either way.
	auto ui = [&](int x, int y) {
		if (x >= f.ttx0 && x < f.ttx1 && y >= f.tty0 && y < f.tty1)
			return false;
		if (f.InDoc(x, y))
			return gKeyLive[static_cast<size_t>(y - f.oy) * f.ow + (x - f.ox)] == 128;
		return f.ZBrushOver(x, y);
	};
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
	// All of ZBrush's canvas in PureRef and Board (their panel reaches its
	// edge), the document's part of it in Classic (NativeFrameNow).
	const int x0 = std::max(wx0, f.fx0), x1 = std::min(wx0 + cols, f.fx1);
	const int y0 = std::max(wy0, f.fy0), y1 = std::min(wy0 + rows, f.fy1);
	const bool exact = fabs(f.vm.zoom - 1) < 1e-6;
	const bool loose = f.vm.zoom < 1;  // averaged down: within a few levels
	const double inv = 1 / f.vm.zoom;
	// gRefLayer is in RefFrame's frame: overlay pixel (xo, yo) is at
	// (xo - gRefX0, yo - gRefY0) in it.
	const uint32_t* ref = reinterpret_cast<const uint32_t*>(gRefLayer.bits);
	const int refW = gRefLayer.w, refH = gRefLayer.h;
	const bool fitting = ReferenceFitActive();
	const uint32_t* giz = gGizmoLayer.bits && gGizmoLayer.w == f.ow && gGizmoLayer.h == f.oh ? reinterpret_cast<const uint32_t*>(gGizmoLayer.bits) : nullptr;
	const int m = (100 - PreviewLevel(ImageAdjustControl::ModelOpacity, gModelOpacity)) * 256 / 100;
	int px = 0, py = 0, pw = 0, ph = 0;
	PanelRect(f.ow, f.oh, px, py, pw, ph);
	const bool hover = PanelHover(f.ow, f.oh, st);
	// The panel's buttons (drawn only while the cursor is on it) stay solid
	// while the panel fades.
	const PanelButtonSet buttons = PanelButtons(px, py, pw, ph);
	AcquireSRWLockExclusive(&gKeyLock);
	if (gKeyLiveW != f.ow || gKeyLiveH != f.oh) {
		gKeyLive.assign(static_cast<size_t>(f.ow) * f.oh, 128);
		gKeyLiveW = f.ow;
		gKeyLiveH = f.oh;
	}
	gLiveDocAt = {f.ox, f.oy};
	gLiveCovers.clear();
	if (f.lx1 > f.lx0)
		gLiveCovers.push_back({f.lx0, f.ly0, f.lx1, f.ly1});
	if (f.ttx1 > f.ttx0)
		gLiveCovers.push_back({f.ttx0, f.tty0, f.ttx1, f.tty1});
	for (int i = 0; i < f.nMenus; ++i)
		gLiveCovers.push_back({f.menus[i].x0, f.menus[i].y0, f.menus[i].x1, f.menus[i].y1});
	// The panel covers ZBrush's canvas widgets too while the cursor is off it.
	int bx0, by0, bx1, by1;
	WidgetBox(f, bx0, by0, bx1, by1);
	const bool coverWidgets = gMode != 0 && !hover && WidgetsAlone(f);
	// Off the document there is no key to tell ZBrush's own drawing from the
	// canvas. Builds up to 370 covered all of it but ZBrush's rectangles
	// (menus, tooltip, Lightbox) and gave ZBrush the whole widget box while
	// the widgets were on top: the box cut a rectangle out of the panel's
	// image, and ZBrush 2025's document frame line, drawn in the column past
	// the document's last pixel, went behind the faded panel (2023's and
	// 2027's fall on the document, where the key keeps them on top). ZBrush's
	// canvas off the document is one colour: read from this frame down the
	// canvas's right edge, below the box and off the document, at five points
	// (the value three agree on: the cursor or a menu over one can't change
	// it). A pixel off the document that is not exactly it is ZBrush's, as
	// the key's 128 is on it. Unknown, the rectangles and box as before.
	bool offDocKnown = false;
	uint32_t offDocCanvas = 0;
	if (gMode != 0) {
		// src is this blit's first pixel in ZBrush's window image (NativeCompose).
		const unsigned char* base = src - static_cast<ptrdiff_t>(wy0) * srcStride - static_cast<ptrdiff_t>(wx0) * 4;
		const int rx = f.vm.vx1 - 1;
		uint32_t seen[5];
		int n = 0;
		for (int k = 0; k < 5 && by1 < f.vm.vy1; ++k) {
			const int ry = by1 + (f.vm.vy1 - by1) * k / 5;
			const bool offDoc = rx < f.ox || rx >= f.ox + f.ow || ry < f.oy || ry >= f.oy + f.oh;
			if (offDoc && rx >= f.vm.vx0 && ry >= f.vm.vy0 && ry < f.vm.vy1 && !f.ZBrushOver(rx, ry))
				seen[n++] = reinterpret_cast<const uint32_t*>(base + static_cast<ptrdiff_t>(ry) * srcStride)[rx] & 0xFFFFFFu;
		}
		for (int i = 0; i < n && !offDocKnown; ++i) {
			int same = 0;
			for (int j = 0; j < n; ++j)
				same += seen[j] == seen[i];
			if (same >= 3) {
				offDocCanvas = seen[i];
				offDocKnown = true;
			}
		}
	}
	// Board Mode takes clicks on the widgets while the panel covers them.
	RECT boardWidgets = {};
	if (gMode == 2 && coverWidgets && gZBrushWnd) {
		POINT a = {bx0, by0}, b = {bx1, by1};
		ClientToScreen(gZBrushWnd, &a);
		ClientToScreen(gZBrushWnd, &b);
		boardWidgets = {a.x, a.y, b.x, b.y};
	}
	gBoardWidgets = boardWidgets;
	// While the camera moves, the panel covers everything in its rectangle
	// (a menu can't be opened mid-drag): the mismatches then are the model.
	const bool camMoving = CameraMoving();
	const bool moving = gMode != 0 && !hover && camMoving;
	// Where each canvas pixel on screen came from (logged while the camera
	// moves): the model by its mask, matched to the composite, or neither.
	volatile LONG fromModel = 0, fromComposite = 0, fromNeither = 0;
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
		const int yo = y - f.oy;
		if (yo - gRefY0 < 0 || yo - gRefY0 >= refH)
			continue;  // the layer not built for this frame yet
		// refRow[xo] for overlay column xo, whatever the layer's frame.
		const uint32_t* refRow = ref + static_cast<size_t>(yo - gRefY0) * refW - gRefX0;
		const bool rowInDoc = yo >= 0 && yo < f.oh;
		unsigned char* key = rowInDoc ? &gKeyLive[static_cast<size_t>(yo) * f.ow] : nullptr;
		const bool panelRow = gMode != 0 && yo >= py && yo < py + ph;
		LONG nModel = 0, nComposite = 0, nNeither = 0;
		for (int x = x0; x < x1; ++x) {
			const uint32_t w = s[x - wx0];
			if (!rowInDoc || x < f.ox || x >= f.ox + f.ow) {
				// Off the document (PureRef and Board, where the document is
				// narrower or shorter than ZBrush's canvas): no composite to
				// tell the canvas from what ZBrush draws over it, so the panel
				// covers its part of the canvas except where ZBrush says its
				// own is (an open menu, its tooltip, the Lightbox), and the
				// head and axis gizmo while they would be on top (the cursor on
				// the panel, or a menu over them).
				const int xo = x - f.ox;
				if (xo - gRefX0 < 0 || xo - gRefX0 >= refW)
					continue;
				const bool inPanel = panelRow && xo >= px && xo < px + pw;
				if (!inPanel || f.ZBrushOver(x, y))
					continue;
				// ZBrush's own drawing off the document (anything but its
				// canvas colour: frame lines, the widgets, the brush cursor)
				// stays on top while the panel fades, as on the document. With
				// the canvas colour unknown, the widget box as before.
				const bool zbOwn = offDocKnown && (w & 0xFFFFFFu) != offDocCanvas;
				if (hover && !moving && zbOwn)
					continue;
				if (!(coverWidgets || moving) && x >= bx0 && x < bx1 && y >= by0 && y < by1 && (!offDocKnown || zbOwn))
					continue;
				const uint32_t rf = refRow[xo];
				uint32_t& out = d[x - wx0];
				if (!hover || InPanelButton(buttons, xo, yo)) {
					out = rf | 0xFF000000u;
				} else {
					const unsigned a = 102;
					const uint32_t p = a << 24 | ((rf >> 16 & 255) * a / 255) << 16 | ((rf >> 8 & 255) * a / 255) << 8 | (rf & 255) * a / 255;
					out = Over(p, w);
				}
				continue;
			}
			const int dx = dxOf[x - x0];
			// The shaded plane's top byte is 1 where the model is and 0 on the
			// empty canvas, and ZBrush copies it into the window image with
			// the colour; what it draws over the canvas has 0 there. So a
			// pixel on screen that is 1 is the model, from whichever frame it
			// came: while the camera moves the composite may already hold the
			// next frame, half drawn, and its depth then put the reference in
			// front of the model. The others are matched to the composite:
			// empty canvas where its depth says so, else what ZBrush drew
			// over the canvas. (Build 282 read a finished frame's colour at
			// the layer's +280, which is null: the layer has only depth.)
			int kindOf = 128;
			if (f.ZBrushOver(x, y)) {
				// Lightbox's panel, ZBrush's tooltip (hovering a tool shows
				// a large one with its picture) or an open menu (Layer's is
				// see-through), over the canvas: ZBrush's, whatever its pixels
				// match (its blend can land exactly on the canvas's colour),
				// and on top of the panel too. Build 388 keyed an open menu's
				// pixels one by one: where its blend matched the canvas they
				// were taken for empty canvas and painted with the panel's
				// backing, dark specks and lines under the Layer menu.
				key[x - f.ox] = 128;
				++nNeither;
				continue;
			} else if ((w >> 24) == 1) {
				kindOf = 0;
				++nModel;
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
			const bool inPanel = gMode != 0 && panelRow && xo >= px && xo < px + pw;
			if (kind == 128 && !(inPanel && (moving || (coverWidgets && x >= bx0 && x < bx1 && y >= by0 && y < by1 && !(x >= f.ttx0 && x < f.ttx1 && y >= f.tty0 && y < f.tty1)) ||
				(x >= f.tx0 && x < f.tx1 && y >= f.ty0 && y < f.ty1 && IsThumbnail(f, x, y, w)))))
				continue;
			uint32_t& out = d[x - wx0];
			const uint32_t rf = fitting ? 0 : refRow[xo];
			if (gMode != 0) {
				if (inPanel) {
					if (!hover || InPanelButton(buttons, xo, yo)) {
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
		InterlockedAdd(&fromModel, nModel);
		InterlockedAdd(&fromComposite, nComposite);
		InterlockedAdd(&fromNeither, nNeither);
	}
	});
	// While the camera moves, once a second: where the canvas pixels on screen
	// were keyed from.
	static ULONGLONG loggedAt = 0;
	static LONG sumModel = 0, sumComposite = 0, sumNeither = 0;
	if (camMoving) {
		sumModel += fromModel;
		sumComposite += fromComposite;
		sumNeither += fromNeither;
		const ULONGLONG t = GetTickCount64();
		if (t - loggedAt >= 1000) {
			loggedAt = t;
			char line[200];
			sprintf_s(line, "moving: canvas pixels model by its mask %ld, matched to the composite %ld, neither %ld",
				sumModel, sumComposite, sumNeither);
			ProjectLog(line, L"");
			sumModel = sumComposite = sumNeither = 0;
		}
	}
	// Thin things ZBrush draws over the canvas (its document frame lines, a
	// pixel or two wide) go behind the panel too, while the cursor is off it.
	// A menu is a solid block of them, long both ways, and stays on top. Done
	// once this blit's key is complete, as the test reads its neighbours.
	if (gMode != 0 && !hover) {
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
		// On the document only (the key covers it; off it the panel covers
		// such lines anyway).
		const int pya = std::max(std::max(y0, f.oy), f.oy + py), pyb = std::min(std::min(y1, f.oy + f.oh), f.oy + py + ph);
		const int pxa = std::max(std::max(x0, f.ox), f.ox + px), pxb = std::min(std::min(x1, f.ox + f.ow), f.ox + px + pw);
		for (int y = pya; y < pyb; ++y) {
			const int yo = y - f.oy;
			if (yo - gRefY0 < 0 || yo - gRefY0 >= refH)
				continue;
			uint32_t* d = dst + static_cast<size_t>(y - wy0) * cols;
			const uint32_t* refRow = ref + static_cast<size_t>(yo - gRefY0) * refW - gRefX0;
			for (int x = pxa; x < pxb; ++x) {
				const int xo = x - f.ox;
				if (ui(xo, yo) && thin(xo, yo))
					d[x - wx0] = refRow[xo] | 0xFF000000u;
			}
		}
	}
	// A menu that opened (or closed) over the widgets in this blit: the
	// canvas is put on screen again with the right choice.
	const bool after = gMode != 0 && !hover && WidgetsAlone(f);
	ReleaseSRWLockExclusive(&gKeyLock);
	if (after != coverWidgets)
		InvalidateCanvas(kRepaintWidgets);
	static int logged = -1;
	if (gMode != 0 && static_cast<int>(after) != logged) {
		logged = after;
		ProjectLog(after ? "panel covers the canvas widgets" : "canvas widgets on top (cursor over the panel, or a menu open over them)", L"");
	}
}

// NativeFrameNow with ZBrush's memory read directly (zbn::Get): ZBrush's own
// thread, in its blit. A fault (a record not as expected) fails this blit's
// compose only, as a failed read did before.
static bool SafeFrameNow(NativeFrame& f)
{
	bool ok = false;
	zbn::tDirectReads = 1;
	__try {
		ok = NativeFrameNow(f);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	zbn::tDirectReads = 0;
	return ok;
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
	{
		PerfScope p(kPerfWindow);
		if (!zbn::Window(win) || win.stride != bh.biWidth * 4 || !gZBrushWnd || !GetClientRect(gZBrushWnd, &client) ||
			win.w < client.right || win.w > client.right + 32 || win.h < client.bottom || win.h > client.bottom + 32)
			return false;
	}
	const uintptr_t at = reinterpret_cast<uintptr_t>(bits), base = reinterpret_cast<uintptr_t>(win.px);
	if (at < base || at - base >= static_cast<size_t>(win.stride) * win.h || (at - base) % 4)
		return false;
	const int wy0 = static_cast<int>((at - base) / win.stride), wx0 = static_cast<int>((at - base) % win.stride / 4);
	const int cols = std::min(static_cast<int>(w), win.w - wx0);
	const int rows = std::min(std::min(static_cast<int>(lines), static_cast<int>(h)), std::min(static_cast<int>(-bh.biHeight), win.h - wy0));
	if (cols <= 0 || rows <= 0)
		return false;
	NativeFrame f;
	{
		PerfScope p(kPerfFrame);
		if (!SafeFrameNow(f) || wx0 >= f.fx1 || wx0 + cols <= f.fx0 || wy0 >= f.fy1 || wy0 + rows <= f.fy0)
			return false;
	}
	// This blit puts all of what Jef composites on screen.
	const bool whole = wx0 <= f.fx0 && wy0 <= f.fy0 && wx0 + cols >= f.fx1 && wy0 + rows >= f.fy1;
	OverlayState st;
	bool rebuilt = false;
	{
		PerfScope p(kPerfLayout);
		if (!NativeLayout(f, st, rebuilt))
			return false;
	}
	// The layer built again for a blit of part of the canvas: the rest still
	// shows the old layout. ZBrush's window image holds all of the canvas as
	// it is now, so this blit composites and puts on screen all of what Jef
	// composites (and the blit's own part), in one go. Builds up to 398 asked
	// ZBrush to repaint the whole canvas instead: 50-105 repaints every 2 s
	// of a pan or zoom on top of ZBrush's own (build 397's timing); 398 left
	// them out while the camera moved, and the rest of the canvas went stale.
	// Only where the blit is to ZBrush's main window itself (its client
	// pixels are its window image's); otherwise the repaint as before.
	int cx0 = wx0, cy0 = wy0, ccols = cols, crows = rows;
	bool widened = false;
	if (rebuilt && !whole) {
		if (WindowFromDC(dc) == gZBrushWnd) {
			const int nx0 = std::max(0, std::min(wx0, f.fx0)), ny0 = std::max(0, std::min(wy0, f.fy0));
			const int nx1 = std::min(win.w, std::max(wx0 + cols, f.fx1)), ny1 = std::min(win.h, std::max(wy0 + rows, f.fy1));
			if (nx1 > nx0 && ny1 > ny0) {
				cx0 = nx0;
				cy0 = ny0;
				ccols = nx1 - nx0;
				crows = ny1 - ny0;
				widened = true;
			}
		}
		if (!widened)
			InvalidateCanvas(kRepaintLayer);
	}
	// Grown only: ZBrush's blits alternate between patches and the whole
	// canvas, and growing a vector zero-fills it, megabytes for each whole
	// one.
	{
		PerfScope p(kPerfPrep);
		const size_t need = static_cast<size_t>(ccols) * crows;
		if (gBlitOut.size() < need)
			gBlitOut.resize(need);
	}
	const unsigned char* src = win.px + static_cast<size_t>(cy0) * win.stride + static_cast<size_t>(cx0) * 4;
	{
		PerfScope p(kPerfRows);
		ComposeRows(src, win.stride, cx0, cy0, ccols, crows, gBlitOut.data(), f, st);
	}
	if (gShownProjectRevision != gReferenceProjectRevision)
		return false;
	BITMAPINFO bi = *bmi;
	bi.bmiHeader.biWidth = ccols;
	bi.bmiHeader.biHeight = -crows;
	bi.bmiHeader.biSizeImage = 0;
	// Window pixel (x, y) goes to (x + xd - wx0, y + yd - wy0) in dc.
	const int dx = xd + (cx0 - wx0), dy = yd + (cy0 - wy0);
	{
		PerfScope p(kPerfRealBlit);
		const int r = gRealBlit(dc, dx, dy, ccols, crows, 0, 0, 0, crows, gBlitOut.data(), &bi, use);
		// ZBrush is told what its own blit would have returned.
		result = widened && r > 0 ? rows : r;
		if (widened) {
			// ZBrush's DC may be clipped to the part it is painting (a paint's
			// update region): the rest through the window's own DC.
			RECT clip = {};
			const RECT want = {dx, dy, dx + ccols, dy + crows};
			RECT inter;
			const int kind = GetClipBox(dc, &clip);
			if (kind == ERROR || !IntersectRect(&inter, &clip, &want) || !EqualRect(&inter, &want)) {
				if (HDC wdc = GetDC(gZBrushWnd)) {
					gRealBlit(wdc, cx0, cy0, ccols, crows, 0, 0, 0, crows, gBlitOut.data(), &bi, use);
					ReleaseDC(gZBrushWnd, wdc);
				}
			}
			InterlockedIncrement(&gPerfWidened);
		}
	}
	InterlockedIncrement(&gComposed);
	gLastFrameAt = GetTickCount();
	return true;
}

// A fault reading ZBrush's objects (a layout this build does not know) turns
// the overlay off instead of taking ZBrush down.
static bool SafeCompose(HDC dc, int xd, int yd, DWORD w, DWORD h, int xs, int ys, UINT start, UINT lines, const VOID* bits,
	const BITMAPINFO* bmi, UINT use, int& result)
{
	const LONG64 t0 = PerfNow();
	__try {
		const bool ok = NativeCompose(dc, xd, yd, w, h, xs, ys, start, lines, bits, bmi, use, result);
		PerfAdd(kPerfCompose, PerfNow() - t0);
		return ok;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		gNativeOk = false;
		return false;
	}
}

static void NoteDocument();

static void RefreshImageAdjustPreview()
{
	ImageAdjustPreview next;
	float value = 0;
	if (gOverlay.visible && gImageAdjustItems[0] && GetKeyState(VK_LBUTTON) < 0 && ZBrushInFront()) {
		if (const uintptr_t item = zbn::CapturedSlider(value)) {
			const auto found = std::find(std::begin(gImageAdjustItems), std::end(gImageAdjustItems), item);
			if (found != std::end(gImageAdjustItems))
				next.control = static_cast<ImageAdjustControl>(1 + (found - gImageAdjustItems));
		}
	}
	switch (next.control) {
	case ImageAdjustControl::None: break;
	case ImageAdjustControl::Gamma: next.value = std::lround(std::clamp(value, 0.2f, 3.0f) * 100); break;
	case ImageAdjustControl::Saturation: next.value = std::lround(std::clamp(value, 0.0f, 200.0f)); break;
	case ImageAdjustControl::ModelOpacity: next.value = std::lround(std::clamp(value, 0.0f, 1.0f) * 100); break;
	default:
		EnterCriticalSection(&gOverlayLock);
		next.view = ImageAdjustView();
		next.project = gReferenceProjectRevision;
		LeaveCriticalSection(&gOverlayLock);
		next.value = value;
		break;
	}
	if (next == gImageAdjustPreview)
		return;
	gImageAdjustPreview = next;
	EnterCriticalSection(&gOverlayLock);
	gRedrawPending = true;
	LeaveCriticalSection(&gOverlayLock);
	if (gMode == 2 && BoardWindowUp())
		BoardRedraw();
	else
		InvalidateCanvas(kRepaintAdjust);
}

static int WINAPI NativeBlit(HDC dc, int xd, int yd, DWORD w, DWORD h, int xs, int ys, UINT start, UINT lines, const VOID* bits,
	const BITMAPINFO* bmi, UINT use)
{
	InterlockedIncrement(&gBlits);
	if (gNativeOk) {
		NoteDocument();
		RefreshImageAdjustPreview();
	}
	int result = 0;
	const LONG64 t0 = PerfNow();
	// ZBrush's screensaver shows over everything, the references too.
	bool saver = false;
	if (gNativeOk && gOverlay.visible) {
		saver = zbn::ScreensaverOn();
		PerfAdd(kPerfScreensaver, PerfNow() - t0);
	}
	if (gNativeOk && gOverlay.visible && !saver && SafeCompose(dc, xd, yd, w, h, xs, ys, start, lines, bits, bmi, use, result)) {
		PerfAdd(kPerfBlitAll, PerfNow() - t0);
		return result;
	}
	if (!gNativeOk && gOverlay.visible) {
		gOverlay.visible = false;
		if (FILE* f = OpenLog()) {
			fprintf(f, "%lu overlay off: a fault reading ZBrush's display\n", GetTickCount());
			fclose(f);
		}
	}
	// Includes a compose that gave up part-way (it then falls back to this).
	const LONG64 t1 = PerfNow();
	result = gRealBlit(dc, xd, yd, w, h, xs, ys, start, lines, bits, bmi, use);
	PerfAdd(kPerfBlitPass, PerfNow() - t1);
	if (gOverlay.visible)
		PerfAdd(kPerfBlitAll, t1 - t0);  // Jef's attempt only
	return result;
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
static DepthBuffer ReadNativeDepth()
{
	DepthBuffer depth;
	zbn::Img z;
	if (zbn::Depth(z)) {
		depth.ok = true;
		depth.base = reinterpret_cast<uintptr_t>(z.px);
		depth.image = z.obj;
		depth.pitch = z.stride;
		depth.stride = sizeof(float);
		depth.w = z.w;
		depth.h = z.h;
		depth.bg = zbn::EmptyIn(z) + 1;
	}
	return depth;
}

static void NativeDepth()
{
	gDepth = ReadNativeDepth();
}

static LRESULT CALLBACK WorkerProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_RS_AUTOFIT:
		// The key as the latest blit left it (the script may have just
		// framed the model), not as the worker last copied it.
		CopyKeyShare();
		{
			LRESULT r;
			try { r = AutoFitOnOverlay(reinterpret_cast<AutoFitPhoto*>(lp)); } catch (...) { r = -8; }
			if (r == 1)
				LogPlacement("auto fit applied, still framed");
			return r;
		}
	case WM_RS_ADJUSTUNDO: {
		EnterCriticalSection(&gOverlayLock);
		const bool changed = gAdjust && AdjustUndo(wp != 0);
		if (changed) gRedrawPending = true;
		LeaveCriticalSection(&gOverlayLock);
		if (changed) {
			LogPlacement(wp ? "reference placement redo" : "reference placement undo");
			InvalidateCanvas(kRepaintAdjust);
		}
		return 0;
	}
	case WM_RS_REDRAW:
		EnterCriticalSection(&gOverlayLock);
		gRedrawPending = true;
		LeaveCriticalSection(&gOverlayLock);
		InvalidateCanvas(kRepaintAsked);
		return 0;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

// Where the shown reference is against the model, for the log: ZBrush's
// camera and document, the view's anchor, the image's own placement and the
// rectangle it lands on, and the box the model fills on screen (the last
// blit's key). Written after Auto Fit puts the view back, after a turn
// settles and after an image loads, to find what moved a reference that
// fitted (2027: Front was off after fitting Side, with its saved placement
// and the model's outline both as they were after its fit).
static volatile DWORD gPlaceLogAt = 0;
static const char* volatile gPlaceLogWhy = "";
static void RequestPlacementLog(const char* why, DWORD delay)
{
	gPlaceLogWhy = why;
	gPlaceLogAt = GetTickCount() + delay;
}
static void LogPlacement(const char* why)
{
	double pos[3] = {}, sc[3] = {}, m[9] = {};
	const bool cam = zbn::Camera(pos, sc, m);
	zbn::ViewMap vm;
	const bool view = zbn::View(vm);
	EnterCriticalSection(&gOverlayLock);
	const OverlayState st = gOverlay;
	const int slot = gActiveView, iw = gImgW, ih = gImgH;
	const double anchor = gAnchorScale;
	LeaveCriticalSection(&gOverlayLock);
	double ix = 0, iy = 0, iwd = 0, iht = 0;
	const bool img = ImageRectFor(st, iw, ih, ix, iy, iwd, iht);
	int mx0 = INT_MAX, my0 = INT_MAX, mx1 = -1, my1 = -1, kw = 0, kh = 0;
	AcquireSRWLockShared(&gKeyLock);
	kw = gKeyLiveW;
	kh = gKeyLiveH;
	for (int y = 0; y < kh; ++y)
		for (int x = 0; x < kw; ++x)
			if (gKeyLive[static_cast<size_t>(y) * kw + x] == 0) {
				mx0 = std::min(mx0, x);
				my0 = std::min(my0, y);
				mx1 = std::max(mx1, x + 1);
				my1 = std::max(my1, y + 1);
			}
	ReleaseSRWLockShared(&gKeyLock);
	char line[1024];
	snprintf(line, sizeof line,
		"placement (%s): view %d; camera %s pos %.3f %.3f %.3f scale %.4f %.4f %.4f rot %.4f %.4f %.4f; "
		"document %s at %.2f %.2f zoom %.5f size %.1f x %.1f; overlay doc %.1f x %.1f, pixels per doc %.5f, "
		"ratio %.5f fix %.5f px %.3f py %.3f, anchor scale %.4f at %.3f %.3f, offset %.3f %.3f; "
		"image %d x %d scale %.5f %.5f at %.3f %.3f turn %.3f -> %s %.1f %.1f %.1f x %.1f; "
		"model on screen %d %d to %d %d (key %d x %d)",
		why, slot, cam ? "read" : "not read", pos[0], pos[1], pos[2], sc[0], sc[1], sc[2], m[0], m[4], m[8],
		view ? "read" : "not read", vm.ox, vm.oy, vm.zoom, vm.docW, vm.docH, st.docW, st.docH, st.pixelsPerDoc,
		st.ratio, st.fix, st.px, st.py, anchor, st.ax, st.ay, st.offX, st.offY,
		iw, ih, st.imgSX, st.imgSY, st.imgX, st.imgY, st.imgRot, img ? "rect" : "no rect", ix, iy, iwd, iht,
		mx1 > mx0 ? mx0 : -1, mx1 > mx0 ? my0 : -1, mx1, my1, kw, kh);
	ProjectLog(line, L"");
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
		if (gCanvasDeferred && !ZBrushDialogUp())
			InvalidateCanvas(kRepaintDialog);
		if (const DWORD at = gPlaceLogAt; at && static_cast<LONG>(GetTickCount() - at) >= 0) {
			gPlaceLogAt = 0;
			LogPlacement(gPlaceLogWhy);
		}
		if (gAdjustEscape) {
			EnterCriticalSection(&gOverlayLock);
			gAdjustEscape = false;
			if (gAdjust) {
				FinishAdjustDrag();
				gAdjust = false;
				gAdjustDrag = 0;
				gRedrawPending = true;
				ClearAdjustHint();
			}
			LeaveCriticalSection(&gOverlayLock);
			InvalidateCanvas(kRepaintAdjust);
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
			EnterCriticalSection(&gOverlayLock);
			const int tip = hover ? PanelFitHover(st) : -1;
			LeaveCriticalSection(&gOverlayLock);
			const bool tipChanged = gFitHoverSlot.exchange(tip) != tip;
			if (hover != hoverDrawn || tipChanged) {
				hoverDrawn = hover;
				// The layer again: the panel's buttons show only while the
				// cursor is on it (BuildRefLayer).
				if (gMode == 1) {
					EnterCriticalSection(&gOverlayLock);
					gRedrawPending = true;
					LeaveCriticalSection(&gOverlayLock);
				}
				InvalidateCanvas(kRepaintHover);
			}
			// The camera settled: the whole canvas is put on screen once more,
			// composited from ZBrush's finished frame (PureRef's panel stops
			// covering everything in its rectangle).
			static bool movingDrawn = false;
			const bool moving = CameraMoving();
			if (movingDrawn && !moving)
				InvalidateCanvas(kRepaintStopped);
			movingDrawn = moving;
			const LONG64 passAt = PerfNow();
			// The key as the blits left it, only when one has composited since
			// the last copy: unchanged otherwise. Builds up to 399 copied all of
			// it every pass (1-2 ms), holding gKeyLock against the blits.
			static LONG keyCopiedAt = -1;
			if (const LONG composed = gComposed; composed != keyCopiedAt) {
				keyCopiedAt = composed;
				PerfScope p(kPerfKeyCopy);
				CopyKeyShare();
			}
			{ PerfScope p(kPerfTrackWait); EnterCriticalSection(&gTrackLock); }
			{ PerfScope p(kPerfRot); RotFollow(); }
			{ PerfScope p(kPerfDepthRead); NativeDepth(); }
			// A reference can change while this pass is waiting for the
			// tracking lock. Use the same placement as the locked view.
			EnterCriticalSection(&gOverlayLock);
			const OverlayState tracked = gOverlay;
			LeaveCriticalSection(&gOverlayLock);
			if (!gAutoFitCapturing) {
				{ PerfScope p(kPerfViewJob); ViewJobStep(tracked); }
				{ PerfScope p(kPerfRefresh); ViewRefreshStep(tracked); }
			}
			{ PerfScope p(kPerfDepthMap); DepthMapStep(tracked); }
			LeaveCriticalSection(&gTrackLock);
			PerfAdd(kPerfPass, PerfNow() - passAt);
			// A layout these changed (a view snapped to, a frame for the
			// cells) shows once ZBrush puts the canvas on screen again: asked
			// for here, as ZBrush may be idle.
			EnterCriticalSection(&gOverlayLock);
			const bool pending = gRedrawPending;
			LeaveCriticalSection(&gOverlayLock);
			if (pending || gRebuildWanted)
				InvalidateCanvas(pending ? kRepaintPending : kRepaintRebuild);
		}
		const DWORD now = GetTickCount();
		if (now - fpsAt >= 1000) {
			const LONG n = gComposed;
			gFps = (n - fpsFrom) * 1000.0 / (now - fpsAt);
			fpsFrom = n;
			fpsAt = now;
		}
		PerfLog(st.visible);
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
	if (FILE* f = OpenLog()) {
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
	gCameraView = -1;
	gShownSet = false;
	gRedrawPending = true;
	// Only a view's image is shown, once its view is snapped to.
	LoadViews();
	LoadDisplay();
	BlankView();
	// References added without a model take this start's camera.
	gAwaitModel = AnyProvisional();
	LeaveCriticalSection(&gOverlayLock);
	// The canvas, for the first repaint (the blits set it from then on).
	NativeFrame f;
	if (NativeFrameNow(f))
		gCanvasRect = {f.fx0, f.fy0, f.fx1, f.fy1};
	InvalidateCanvas(kRepaintStart);
	ViewLog("overlay on", -1);
	return 100;
}

// text: "docW docH": Overlay pressed with no model in Edit, so there is no
// camera. Starts it on a stand-in camera (the document's middle, ratio 1,
// kStandInScale) so images can be loaded first; the first model camera that
// reads is adopted (AdoptModelCamera). Returns as RSOverlayStart.
ZFUNC RSOverlayStartNoModel(char* text, double, char*, int, char*, int, char**)
{
	double dw, dh;
	if (!text || sscanf(text, "%lf %lf", &dw, &dh) != 2 || dw < 1 || dh < 1)
		return -1;
	char args[256];
	sprintf_s(args, "%.3f %.3f 1 %.3f %.3f %.3f %.3f %.3f", dw, dh, dw * 0.5, dh * 0.5, dw * 0.5, dh * 0.5, kStandInScale);
	const float result = RSOverlayStart(args, 0, nullptr, 0, nullptr, 0, nullptr);
	if (result > 0) {
		EnterCriticalSection(&gOverlayLock);
		gAwaitModel = true;
		LeaveCriticalSection(&gOverlayLock);
		if (FILE* f = OpenLog()) {
			fprintf(f, "%lu overlay on without a model: stand-in camera until a model is in Edit\n", GetTickCount());
			fclose(f);
		}
	}
	return result;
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
// Classic, 1 PureRef, 2 Board; -1 switches between Classic and PureRef),
// "left" (the panel on the left), "multi" (two
// views in the panel), "auto3d" (3D Auto Track), "a" and "b" (the two views,
// view slots), "back" (the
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
				gCells[cell] = (gCells[cell] + 2) % kViewSlots - 1;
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
		strcmp(name, "multi") == 0 ? &gMulti :
		strcmp(name, "a") == 0 ? &gMultiA : strcmp(name, "b") == 0 ? &gMultiB :
		strcmp(name, "auto3d") == 0 ? &gAuto3D : strcmp(name, "symmetry") == 0 ? &gSymmetry : strcmp(name, "autopersp") == 0 ? &gAutoPersp : strcmp(name, "back") == 0 ? &gBackGrey : strcmp(name, "gamma") == 0 ? &gGamma : strcmp(name, "sat") == 0 ? &gSat : strcmp(name, "modelop") == 0 ? &gModelOpacity : strcmp(name, "zoomout") == 0 ? &gCellZoomOut : nullptr;
	float result = -1;
	if (field) {
		const bool view = field == &gMultiA || field == &gMultiB;
		const int old = *field;
		const bool level = field == &gBackGrey || field == &gGamma || field == &gSat || field == &gModelOpacity || field == &gCellZoomOut;
		if (field == &gMode && value == -1)
			gMode = gMode == 0 ? 1 : gMode == 1 ? 0 : gModeBeforeBoard;  // Switch Mode (K): Classic and PureRef; Board goes back to the one it came from
		else if (field == &gMode && value >= 0) {
			if (value == 2 && gMode != 2)
				gModeBeforeBoard = gMode;
			gMode = value <= 2 ? value : 0;
		}
		else if (value == -1 && !level)
			*field = view ? (*field + 1) % kDefaultView : !*field;
		else if (view && (value == -3 || value == -4)) {
			LoadViews();
			const int other = field == &gMultiA ? gMultiB : gMultiA;
			*field = StepViewWithImage(*field, other, value == -4 ? 1 : -1);
		}
		else if (view && value == -5)
			*field = -1;
		else if (value >= 0)
			*field = view ? value % kDefaultView : field == &gBackGrey ? (value > 0 ? std::min(value, 255) : 48) :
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
			for (int s : kPureRefViewOrder)
				if (gViews[s].used && s != gActiveView)
					have.push_back(s);
			if (!ViewHasImage(gMultiA))
				for (int s : have)
					if (s != gMultiB || !ViewHasImage(gMultiB)) {
						gMultiA = s;
						break;
					}
			if (!ViewHasImage(gMultiB) || gMultiB == gMultiA)
				for (int s : have)
					if (s != gMultiA) {
						gMultiB = s;
						break;
					}
		}
		if (value != -2) {
			if (old != *field) {
				if (view) {
					if (old >= 0)
						gPanelBlank[old] = false;
					if (*field >= 0)
						gPanelBlank[*field] = false;
				} else if (field == &gMulti || field == &gMode) {
					std::fill(std::begin(gPanelBlank), std::end(gPanelBlank), false);
					gSinglePick = -2;
				}
				if ((field == &gMulti || field == &gMode) && gMode == 1)
					FollowSnappedPanel(gCameraView);
			}
			if (FILE* f = OpenLog()) {
				fprintf(f, "%lu display %s (upper %d lower %d)\n", GetTickCount(), text, gMultiA, gMultiB);
				fclose(f);
			}
			SaveDisplay();
			gRedrawPending = true;
			if (gMode != 0) {
				gAdjust = false;  // Adjust Image works on the Classic view
				ClearAdjustHint();
			}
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

namespace auto_fit_portrait {

struct Face {
    double x = 0, y = 0, width = 0, height = 0;
};

struct Faces {
    Face photo, model;
};

inline Faces Detect(const auto_fit_features::Field& photo, const auto_fit_features::Field& model)
{
    Faces faces;
#if __has_include(<winrt/Windows.Media.FaceAnalysis.h>)
    // Face detection is local. Use a separate apartment so ZBrush's or a
    // codec's COM initialization cannot change how the async API runs.
    std::thread detection([&] {
        try {
            winrt::init_apartment();
            struct Apartment {
                ~Apartment() { winrt::uninit_apartment(); }
            } apartment;
            using namespace winrt::Windows;
            using Media::FaceAnalysis::FaceDetector;
            if (!FaceDetector::IsSupported())
                return;
            const auto detector = FaceDetector::CreateAsync().get();
            const auto find = [&](const auto_fit_features::Field& field) -> Face {
                std::vector<uint8_t> bytes;
                bytes.reserve(field.image.size());
                for (double pixel : field.image)
                    bytes.push_back(static_cast<uint8_t>(std::clamp(pixel, 0.0, 255.0)));
                Storage::Streams::DataWriter writer;
                writer.WriteBytes(bytes);
                const auto bitmap = Graphics::Imaging::SoftwareBitmap::CreateCopyFromBuffer(writer.DetachBuffer(),
                    Graphics::Imaging::BitmapPixelFormat::Gray8, field.w, field.h);
                const auto found = detector.DetectFacesAsync(bitmap).get();
                if (found.Size() != 1)
                    return {};
                const auto box = found.GetAt(0).FaceBox();
                return {box.X + (box.Width - 1) * .5, box.Y + (box.Height - 1) * .5,
                    double(box.Width), double(box.Height)};
            };
            faces.photo = find(photo);
            if (faces.photo.width >= 32)
                faces.model = find(model);
        } catch (...) {
            // The whole-image fitter remains available on systems without
            // the Windows face detector or its grayscale format.
        }
    });
    detection.join();
#endif
    return faces;
}

struct Result {
    auto_fit::Fit fit;
    auto_fit::Fit runnerUp;
    auto_fit_features::Evidence evidence;
    double score = 0, rival = 0;
    bool accepted = false, eyeAnchored = false;
};

struct PortraitLandmarks {
    std::array<auto_fit::Point, 2> eyes{};
    auto_fit::Point nose{};
    double mouthY = 0;
    bool usable = false;
};

static PortraitLandmarks ReadPortraitLandmarks(const auto_fit_features::Field& field, const Face& face, bool sculpt)
{
    PortraitLandmarks found;
    if (face.width < 32 || face.height < 32)
        return found;
    const auto fine = auto_fit_features::Blur(field.image, field.w, field.h, std::max(.7, face.width * .009));
    const auto coarse = auto_fit_features::Blur(field.image, field.w, field.h, face.width * .032);
    const auto contrast = [&](int x, int y) {
        const size_t at = size_t(y) * field.w + x;
        return coarse[at] - fine[at];
    };
    const auto peak = [&](double u, double v, double rx, double ry, double polarity) {
        const double cx = face.x + u * face.width, cy = face.y + v * face.height;
        const int x0 = std::max(0, int(ceil(cx - rx * face.width))), x1 = std::min(field.w, int(floor(cx + rx * face.width)) + 1);
        const int y0 = std::max(0, int(ceil(cy - ry * face.height))), y1 = std::min(field.h, int(floor(cy + ry * face.height)) + 1);
        double best = 0, strength = 0;
        auto_fit::Point point{};
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const double dx = (x - cx) / (.65 * rx * face.width), dy = (y - cy) / (.70 * ry * face.height);
                const double signal = polarity * contrast(x, y);
                const double score = signal * exp(-.5 * (dx * dx + dy * dy));
                if (score > best) {
                    point = {double(x), double(y)};
                    best = score;
                    strength = signal;
                }
            }
        return std::pair(point, strength);
    };
    for (int eye = 0; eye < 2; ++eye) {
        // A photograph gives a dark iris. The depth render gives a bright
        // upper lid with its eye centre slightly below that highlight.
        auto [point, strength] = peak(eye ? .225 : -.225, sculpt ? -.091 : -.103, .10, .063, sculpt ? -1 : 1);
        if (strength < 16)
            return found;
        if (sculpt)
            point.y += .031 * face.height;
        found.eyes[eye] = point;
    }
    const double separation = found.eyes[1].x - found.eyes[0].x;
    if (separation < .33 * face.width || separation > .59 * face.width ||
        fabs(found.eyes[1].y - found.eyes[0].y) > .085 * face.height)
        return found;
    const auto [nose, noseStrength] = peak(0, .073, .075, .075, -1);
    if (noseStrength < 11)
        return found;
    found.nose = nose;

    // Measure the lip line across the centre of the face. Averaging the
    // row gives less influence to a single beard hair or a mouth corner.
    const double line = face.y + .235 * face.height;
    const int x0 = std::max(0, int(ceil(face.x - .21 * face.width)));
    const int x1 = std::min(field.w, int(floor(face.x + .21 * face.width)) + 1);
    const int y0 = std::max(0, int(ceil(line - .09 * face.height)));
    const int y1 = std::min(field.h, int(floor(line + .09 * face.height)) + 1);
    if (x1 <= x0)
        return found;
    std::vector<double> weights(x1 - x0);
    double total = 0, bestRow = 0, mouthStrength = 0;
    for (int x = x0; x < x1; ++x) {
        const double dx = (x - face.x) / (.12 * face.width);
        weights[x - x0] = exp(-.5 * dx * dx);
        total += weights[x - x0];
    }
    for (int y = y0; y < y1; ++y) {
        double signal = 0;
        for (int x = x0; x < x1; ++x)
            signal += contrast(x, y) * weights[x - x0];
        signal /= total;
        const double dy = (y - line) / (.065 * face.height);
        const double score = signal * exp(-.5 * dy * dy);
        if (score > bestRow) {
            bestRow = score;
            mouthStrength = signal;
            found.mouthY = y;
        }
    }
    const double eyeY = (found.eyes[0].y + found.eyes[1].y) * .5;
    found.usable = mouthStrength >= 12 && nose.y - eyeY >= .12 * face.height &&
        nose.y - eyeY <= .245 * face.height && found.mouthY - nose.y >= .085 * face.height &&
        found.mouthY - nose.y <= .22 * face.height;
    return found;
}

static bool FitPortraitEyeLine(const auto_fit_features::Field& photo, const auto_fit_features::Field& model,
    const Faces& faces, double nominal, auto_fit::Fit& fit)
{
    const auto a = ReadPortraitLandmarks(photo, faces.photo, false);
    const auto b = ReadPortraitLandmarks(model, faces.model, true);
    if (!a.usable || !b.usable)
        return false;
    const auto delta = [](const std::array<auto_fit::Point, 2>& eyes) {
        return auto_fit::Point{eyes[1].x - eyes[0].x, eyes[1].y - eyes[0].y};
    };
    const auto mid = [](const std::array<auto_fit::Point, 2>& eyes) {
        return auto_fit::Point{(eyes[0].x + eyes[1].x) * .5, (eyes[0].y + eyes[1].y) * .5};
    };
    const auto da = delta(a.eyes), db = delta(b.eyes), ca = mid(a.eyes), cb = mid(b.eyes);
    const double eyeScale = hypot(db.x, db.y) / hypot(da.x, da.y);
    const double angle = atan2(db.y, db.x) - atan2(da.y, da.x);
    if (fabs(log(eyeScale / nominal)) > .19 || fabs(angle) > .20)
        return false;
    const double c = cos(angle), s = sin(angle);
    const auto relative = [&](double x, double y) {
        return auto_fit::Point{c * (x - ca.x) - s * (y - ca.y), s * (x - ca.x) + c * (y - ca.y)};
    };
    const auto nose = relative(a.nose.x, a.nose.y), mouth = relative(faces.photo.x, a.mouthY);
    const double initial = sqrt(eyeScale * nominal);
    const auto supports = [&](double scale, double lowerTolerance) {
        return fabs(cb.x + scale * nose.x - b.nose.x) < .080 * faces.model.width &&
            fabs(cb.y + scale * nose.y - b.nose.y) < .060 * faces.model.height &&
            fabs(cb.y + scale * mouth.y - b.mouthY) < lowerTolerance * faces.model.height;
    };
    // Independently measured nose and mouth must support the eye-line fit.
    // Only then use them for a small scale correction, keeping the eyes fixed.
    if (nose.y <= 0 || mouth.y <= 0 || !supports(initial, .069))
        return false;
    const double noseScale = (b.nose.y - cb.y) / nose.y, mouthScale = (b.mouthY - cb.y) / mouth.y;
    const double scale = std::clamp(.72 * initial + .18 * noseScale + .10 * mouthScale, initial * .94, initial * 1.06);
    if (!supports(scale, .056) || fabs(scale / eyeScale - 1) * hypot(db.x, db.y) * .5 > .043 * faces.model.width)
        return false;
    const auto centre = relative((photo.w - 1) * .5, (photo.h - 1) * .5);
    const double lowerError = hypot(cb.x + scale * nose.x - b.nose.x, cb.y + scale * nose.y - b.nose.y) +
        fabs(cb.y + scale * mouth.y - b.mouthY);
    fit = {scale, angle, cb.x + scale * centre.x, cb.y + scale * centre.y, lowerError / (2 * faces.model.height)};
    return true;
}

inline bool InFace(int x, int y, const Face& face)
{
    const double u = (x - face.x) / (face.width * .49);
    const double v = (y - face.y) / (face.height * .47);
    return u * u + v * v < 1;
}

inline Result Match(const auto_fit_features::Field& photo, const auto_fit_features::Field& model, const Faces& faces)
{
    using namespace auto_fit_features;
    const Face& a = faces.photo;
    const Face& b = faces.model;
    Result out;
    if (a.width < 32 || a.height < 32 || b.width < 32 || b.height < 32)
        return out;
    const double widthScale = b.width / a.width, heightScale = b.height / a.height;
    if (fabs(log(widthScale / heightScale)) > .20)
        return out;
    const double nominal = sqrt(widthScale * heightScale);
    Field facePhoto = photo, faceModel = model;
    for (int y = 0; y < photo.h; ++y)
        for (int x = 0; x < photo.w; ++x)
            if (!InFace(x, y, a))
                facePhoto.dx[y * photo.w + x] = facePhoto.dy[y * photo.w + x] = 0;
    for (int y = 0; y < model.h; ++y)
        for (int x = 0; x < model.w; ++x)
            if (!InFace(x, y, b))
                faceModel.mask[y * model.w + x] = 0;
    const auto samples = BalancedSamples(Samples(faceModel));
    if (samples.size() < 60)
        return out;
    const double patchRadius = std::clamp(b.width * .014, 1.0, 3.0);
    std::vector<Sample> patchPoints;
    const size_t patchStep = std::max(size_t(1), samples.size() / 600);
    for (size_t i = 0; i < samples.size(); i += patchStep)
        patchPoints.push_back(samples[i]);
    const auto profiles = Profiles(faceModel, patchPoints, patchRadius);
    const double ax = a.x - (photo.w - 1) * .5, ay = a.y - (photo.h - 1) * .5;
    const auto offset = [&](const auto_fit::Fit& f) {
        const double c = cos(f.angle), s = sin(f.angle);
        return std::pair(f.x + f.scale * (c * ax - s * ay) - b.x,
            f.y + f.scale * (s * ax + c * ay) - b.y);
    };
    const auto objective = [&](const auto_fit::Fit& f, size_t stride) {
        const auto [x, y] = offset(f);
        if (fabs(log(f.scale / nominal)) > .23 || fabs(f.angle) > .34 ||
            fabs(x) > b.width * .16 || fabs(y) > b.height * .15)
            return -1.0;
        const double dx = x / (b.width * .16), dy = y / (b.height * .15);
        const double ds = log(f.scale / nominal) / .23, da = f.angle / .34;
        const double prior = .012 * (dx * dx + dy * dy + ds * ds + da * da);
        return Score(facePhoto, samples, f, stride, false, true) - prior;
    };
    std::vector<auto_fit::Fit> grid;
    for (int z = -4; z <= 4; ++z)
        for (int r = -4; r <= 4; ++r)
            for (int y = -4; y <= 4; ++y)
                for (int x = -4; x <= 4; ++x) {
                    const double scale = nominal * exp(z * .052), angle = r * .075;
                    const double c = cos(angle), s = sin(angle);
                    grid.push_back({scale, angle, b.x + x * b.width * .035 - scale * (c * ax - s * ay),
                        b.y + y * b.height * .032 - scale * (s * ax + c * ay)});
                }
    concurrency::parallel_for(size_t(0), grid.size(), [&](size_t i) {
        grid[i].error = -objective(grid[i], std::max(size_t(1), samples.size() / 300));
    });
    std::stable_sort(grid.begin(), grid.end(), [](const auto& left, const auto& right) { return left.error < right.error; });
    const auto distinct = [&](const auto_fit::Fit& f, const auto_fit::Fit& g) {
        const auto [fx, fy] = offset(f);
        const auto [gx, gy] = offset(g);
        return fabs(f.angle - g.angle) > .15 || fabs(log(f.scale / g.scale)) > .12 ||
            hypot(fx - gx, fy - gy) > b.width * .10;
    };
    std::vector<auto_fit::Fit> seeds;
    for (const auto& candidate : grid) {
        if (std::all_of(seeds.begin(), seeds.end(), [&](const auto& seed) { return distinct(candidate, seed); }))
            seeds.push_back(candidate);
        if (seeds.size() == 8)
            break;
    }
    auto refined = seeds;
    concurrency::parallel_for(size_t(0), refined.size(), [&](size_t i) {
        const auto score = [&](const auto_fit::Fit& fit) {
            const double edges = objective(fit, 1);
            return edges < -.5 ? edges : edges + .25 * ProfileScore(facePhoto, profiles, fit, patchRadius, model.epsilon);
        };
        auto fit = MinimizeLocal(seeds[i], score, .095, b.width * .085, .13);
        fit.error = -score(fit);
        refined[i] = fit;
    });
    out.fit = *std::min_element(refined.begin(), refined.end(), [](const auto& left, const auto& right) { return left.error < right.error; });
    out.score = -out.fit.error;
    for (const auto& candidate : refined)
        if (distinct(out.fit, candidate) && -candidate.error > out.rival) {
            out.rival = -candidate.error;
            out.runnerUp = candidate;
        }
    out.evidence = Assess(facePhoto, faceModel, out.fit);
    out.accepted = out.evidence.reliable && out.evidence.supportedRegions >= 3 && out.evidence.validationGain > .15 &&
        out.score > .04 && out.score > out.rival * 1.12;
    if (!out.accepted && FitPortraitEyeLine(photo, model, faces, nominal, out.fit)) {
        out.eyeAnchored = true;
        out.accepted = true;
    }
    return out;
}

}  // namespace auto_fit_portrait

namespace auto_fit_subject {

struct Image {
    int w = 0, h = 0;
    uint64_t signature = 0;
    bool transparent = false;
    std::vector<uint32_t> pixels;
};

struct Mark {
    double x, y;  // normalized image coordinates
    bool subject;
};

struct Mask {
    int w = 0, h = 0;
    uint64_t signature = 0;
    bool guided = false;
    std::vector<unsigned char> pixels;
    std::vector<Mark> marks;
};

static Image ReadImage(Gdiplus::Bitmap& source)
{
    Image out;
    if (!source.GetWidth() || !source.GetHeight())
        return out;
    const double factor = std::min(1.0, 256.0 / std::max(source.GetWidth(), source.GetHeight()));
    out.w = std::max(1, int(ceil(source.GetWidth() * factor)));
    out.h = std::max(1, int(ceil(source.GetHeight() * factor)));
    Gdiplus::Bitmap scaled(out.w, out.h, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics graphics(&scaled);
        graphics.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        if (!DrawResampled(graphics, source, out.w, out.h))
            return {};
    }
    Gdiplus::Rect rect(0, 0, out.w, out.h);
    Gdiplus::BitmapData locked;
    if (scaled.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &locked) != Gdiplus::Ok)
        return {};
    out.pixels.resize(size_t(out.w) * out.h);
    for (int y = 0; y < out.h; ++y)
        memcpy(out.pixels.data() + size_t(y) * out.w, static_cast<unsigned char*>(locked.Scan0) + y * locked.Stride, out.w * 4);
    scaled.UnlockBits(&locked);
    out.signature = 14695981039346656037ull;
    size_t alpha = 0;
    for (uint32_t pixel : out.pixels) {
        out.signature = (out.signature ^ pixel) * 1099511628211ull;
        alpha += (pixel >> 24) < 128;
    }
    out.transparent = alpha > out.pixels.size() / 100 && alpha < out.pixels.size() * .98;
    return out;
}

static bool Usable(const Mask& mask)
{
    if (mask.w < 8 || mask.h < 8 || mask.pixels.size() != size_t(mask.w) * mask.h)
        return false;
    const size_t count = std::count(mask.pixels.begin(), mask.pixels.end(), 1);
    return count >= 80 && count < mask.pixels.size() * .94;
}

static bool Contains(const Mask& mask, double x, double y)
{
    if (mask.pixels.empty() || x < 0 || y < 0 || x >= 1 || y >= 1)
        return false;
    return mask.pixels[size_t(y * mask.h) * mask.w + size_t(x * mask.w)] != 0;
}

// Exact min-cut on the pixel grid. The terminal costs use colour models;
// graph edges favour continuous regions and weaken across image edges.
class PixelCut {
    struct Edge { int to, next; double residual; };
    std::vector<Edge> edges;
    std::vector<int> head, level, cursor, queue, path;
    double Send(int source, int sink)
    {
        path.clear();
        int node = source;
        while (node != sink) {
            int& at = cursor[node];
            while (at >= 0 && (edges[at].residual <= 1e-6 || level[edges[at].to] != level[node] + 1))
                at = edges[at].next;
            if (at >= 0) {
                path.push_back(at);
                node = edges[at].to;
            } else {
                if (path.empty()) return 0;
                level[node] = -1;
                node = edges[path.back() ^ 1].to;
                path.pop_back();
            }
        }
        double amount = 10000;
        for (int at : path) amount = std::min(amount, edges[at].residual);
        for (int at : path) {
            edges[at].residual -= amount;
            edges[at ^ 1].residual += amount;
        }
        return amount;
    }
    bool Levels(int source, int sink)
    {
        std::fill(level.begin(), level.end(), -1);
        queue.clear();
        queue.push_back(source);
        level[source] = 0;
        for (size_t i = 0; i < queue.size(); ++i) {
            const int node = queue[i];
            for (int at = head[node]; at >= 0; at = edges[at].next) {
                const auto& edge = edges[at];
                if (edge.residual > 1e-6 && level[edge.to] < 0) {
                    level[edge.to] = level[node] + 1;
                    queue.push_back(edge.to);
                }
            }
        }
        return level[sink] >= 0;
    }
public:
    explicit PixelCut(int count) : head(count, -1), level(count), cursor(count) { edges.reserve(size_t(count) * 8); }
    void Add(int from, int to, double forward, double reverse = 0)
    {
        edges.push_back({to, head[from], forward});
        head[from] = static_cast<int>(edges.size()) - 1;
        edges.push_back({from, head[to], reverse});
        head[to] = static_cast<int>(edges.size()) - 1;
    }
    std::vector<unsigned char> Subject(int source, int sink)
    {
        while (Levels(source, sink)) {
            cursor = head;
            while (Send(source, sink) > 1e-6) {}
        }
        std::vector<unsigned char> result(source);
        for (int i = 0; i < source; ++i)
            result[i] = level[i] >= 0;
        return result;
    }
};

static std::array<int, 3> Colour(uint32_t p) { return {int(p & 255), int((p >> 8) & 255), int((p >> 16) & 255)}; }

static Mask Segment(const Image& image, const std::vector<Mark>& marks, bool tryBorder = true)
{
    Mask out{image.w, image.h, image.signature, !marks.empty()};
    out.marks = marks;
    const int w = image.w, h = image.h;
    if (w < 8 || h < 8 || image.pixels.size() != size_t(w) * h)
        return {};
    if (marks.empty() && image.transparent) {
        out.pixels.reserve(image.pixels.size());
        for (auto pixel : image.pixels) out.pixels.push_back((pixel >> 24) >= 128);
        if (Usable(out)) return out;
    }
    if (marks.empty() && tryBorder) {
        std::vector<unsigned char> bgr;
        bgr.reserve(image.pixels.size() * 3);
        for (auto pixel : image.pixels)
            for (int c : Colour(pixel)) bgr.push_back(static_cast<unsigned char>(c));
        auto_fit::Shape conventional;
        if (auto_fit::Photo(bgr, w, h, conventional)) {
            out.pixels = std::move(conventional.mask);
            if (Usable(out)) return out;
        }
    }

    constexpr int bins = 8;
    using Histogram = std::array<double, bins * bins * bins>;
    Histogram foreground{}, background{};
    std::vector<signed char> seeds(image.pixels.size(), 0);
    const auto bin = [](int b, int g, int r) { return (r * bins + g) * bins + b; };
    const auto index = [&](uint32_t pixel) {
        const auto c = Colour(pixel);
        return bin(c[0] >> 5, c[1] >> 5, c[2] >> 5);
    };
    const int border = std::max(1, std::min(w, h) / 25);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int at = y * w + x;
            if (x < border || x >= w - border || y < border)
                ++background[index(image.pixels[at])];
        }
    const bool markedSubject = std::any_of(marks.begin(), marks.end(), [](const Mark& mark) { return mark.subject; });
    const int radius = std::max(3, std::min(w, h) / 20);
    const auto stamp = [&](const Mark& mark) {
        const int cx = std::min(w - 1, int(mark.x * w)), cy = std::min(h - 1, int(mark.y * h));
        for (int y = std::max(0, cy - radius); y < std::min(h, cy + radius + 1); ++y)
            for (int x = std::max(0, cx - radius); x < std::min(w, cx + radius + 1); ++x) {
                const int d2 = (x - cx) * (x - cx) + (y - cy) * (y - cy);
                if (d2 <= radius * radius) {
                    const int at = y * w + x;
                    (mark.subject ? foreground : background)[index(image.pixels[at])] += mark.subject ? 1 : 8;
                    if (d2 <= 4)
                        seeds[at] = mark.subject ? 1 : -1;
                }
            }
    };
    if (!markedSubject) stamp({.5, .5, true});
    for (const auto& mark : marks) stamp(mark);

    const auto smooth = [&](const Histogram& input) {
        Histogram output{};
        double mass = 0;
        for (int r = 0; r < bins; ++r)
            for (int g = 0; g < bins; ++g)
                for (int b = 0; b < bins; ++b) {
                    auto& count = output[bin(b, g, r)];
                    count = .15;
                    for (int dr = -1; dr <= 1; ++dr)
                        for (int dg = -1; dg <= 1; ++dg)
                            for (int db = -1; db <= 1; ++db)
                                count += std::pow(.35, abs(db) + abs(dg) + abs(dr)) * input[bin(
                                    std::clamp(b + db, 0, bins - 1), std::clamp(g + dg, 0, bins - 1), std::clamp(r + dr, 0, bins - 1))];
                    mass += count;
                }
        for (auto& count : output) count /= mass;
        return output;
    };
    const auto fg = smooth(foreground), bg = smooth(background);
    const int source = w * h, sink = source + 1;
    PixelCut graph(sink + 1);
    const auto adjacency = [&](int a, int b) {
        const auto c = Colour(image.pixels[a]), d = Colour(image.pixels[b]);
        double change = 0;
        for (int k = 0; k < 3; ++k) change += (c[k] - d[k]) * (c[k] - d[k]);
        const double affinity = .12 + 3.2 * exp(-change / 1152);
        graph.Add(a, b, affinity, affinity);
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int p = y * w + x, colour = index(image.pixels[p]);
            double preference = std::clamp(log(fg[colour] / bg[colour]) - .35, -4.0, 4.0);
            const double u = 2 * (x + .5) / w - 1, v = 2 * (y + .5) / h - 1;
            preference -= .55 * (u * u + v * v);
            if (!seeds[p] && (x == 0 || x == w - 1 || y == 0)) preference -= 3;
            if (image.transparent && (image.pixels[p] >> 24) < 64) preference -= 8;
            if (seeds[p]) preference = seeds[p] * 1000;
            graph.Add(source, p, std::max(0.0, preference));
            graph.Add(p, sink, std::max(0.0, -preference));
            if (x) adjacency(p, p - 1);
            if (y) adjacency(p, p - w);
        }
    out.pixels = graph.Subject(source, sink);
    // Keep regions connected to a positive mark. This discards isolated
    // patches of similar background colour while keeping holes in objects.
    std::vector<int> component;
    std::vector<unsigned char> kept(out.pixels.size());
    for (int i = 0; i < source; ++i)
        if (seeds[i] > 0 && out.pixels[i]) { kept[i] = 1; component.push_back(i); }
    for (size_t i = 0; i < component.size(); ++i) {
        const int at = component[i], x = at % w, y = at / w;
        const int neighbours[] = {x > 0 ? at - 1 : -1, x + 1 < w ? at + 1 : -1,
            y > 0 ? at - w : -1, y + 1 < h ? at + w : -1};
        for (const int n : neighbours)
            if (n >= 0 && out.pixels[n] && !kept[n]) { kept[n] = 1; component.push_back(n); }
    }
    out.pixels = std::move(kept);
    return Usable(out) ? out : Mask{};
}

static std::wstring Path(int slot, int id)
{
    return ProjectFolder() + L"view" + std::to_wstring(slot) + L"_ref" + std::to_wstring(id + 1) + L"_subject.bin";
}

static Mask Load(const std::wstring& path, const Image& image)
{
    Mask out;
    if (image.pixels.empty() || path.empty()) return out;
    if (FILE* file = jefstore::OpenRead(path)) {
        char line[128];
        unsigned long long signature = 0;
        int guided = 0, markCount = 0;
        if (fgets(line, sizeof line, file) && sscanf(line, "JefSubject1 %d %d %llu %d %d", &out.w, &out.h, &signature, &guided, &markCount) >= 4 &&
            out.w == image.w && out.h == image.h && signature == image.signature && markCount >= 0 && markCount <= 32) {
            out.signature = signature;
            out.guided = guided != 0;
            for (int i = 0; i < markCount; ++i) {
                double x = 0, y = 0;
                int subject = 0;
                if (!fgets(line, sizeof line, file) || sscanf(line, "%lf %lf %d", &x, &y, &subject) != 3 ||
                    !(x >= 0 && x < 1 && y >= 0 && y < 1) || (subject != 0 && subject != 1)) break;
                out.marks.push_back({x, y, subject != 0});
            }
            out.pixels.resize(image.pixels.size());
            if (out.marks.size() != size_t(markCount) || fread(out.pixels.data(), 1, out.pixels.size(), file) != out.pixels.size() ||
                std::any_of(out.pixels.begin(), out.pixels.end(), [](unsigned char v) { return v > 1; }))
                out = {};
        }
        fclose(file);
    }
    return Usable(out) ? out : Mask{};
}

static bool Save(const std::wstring& path, const Mask& mask)
{
    if (path.empty() || !Usable(mask)) return false;
    return jefstore::WriteFileSafe(path, [&](FILE* file) {
        bool written = fprintf(file, "JefSubject1 %d %d %llu %d %zu\n", mask.w, mask.h,
            static_cast<unsigned long long>(mask.signature), mask.guided ? 1 : 0, mask.marks.size()) > 0;
        for (const auto& mark : mask.marks)
            written = written && fprintf(file, "%.17g %.17g %d\n", mark.x, mark.y, mark.subject ? 1 : 0) > 0;
        written = written && fwrite(mask.pixels.data(), 1, mask.pixels.size(), file) == mask.pixels.size();
        return written;
    }, true, mask.pixels.size() + 4096);
}

struct Pair { double photoX, photoY, modelX, modelY; };
struct Pose { auto_fit::Fit fit; std::vector<auto_fit::Fit> alternatives; double rival = 1, overlap = 0; bool accepted = false; };

// Check the complete masks as well as the trimmed contour distance. A crop
// or a bright patch inside the subject can have a convincing partial edge.
static double Overlap(const auto_fit::Shape& photo, const auto_fit::Shape& model, const auto_fit::Fit& fit)
{
    if (!(fit.scale > 0)) return 0;
    const double c = cos(fit.angle) / fit.scale, s = sin(fit.angle) / fit.scale;
    int intersection = 0;
    for (int y = 0; y < model.h; ++y)
        for (int x = 0; x < model.w; ++x) {
            if (!model.mask[size_t(y) * model.w + x]) continue;
            const double u = x - fit.x, v = y - fit.y;
            const int px = static_cast<int>(floor(photo.cx + c * u + s * v + .5));
            const int py = static_cast<int>(floor(photo.cy - s * u + c * v + .5));
            if (px >= 0 && px < photo.w && py >= 0 && py < photo.h && photo.mask[size_t(py) * photo.w + px])
                ++intersection;
        }
    const double projected = photo.area * fit.scale * fit.scale;
    const double shared = std::min(projected, static_cast<double>(intersection));
    return shared / (projected + model.area - shared);
}

static Pose Match(const auto_fit::Shape& photo, const auto_fit::Shape& model, const Pair* point)
{
    using auto_fit::Fit;
    Pose out;
    if (photo.edge.empty() || model.edge.empty()) return out;
    const auto centre = [&](Fit& f) {
        if (point) {
            const double x = (point->photoX - photo.cx) * f.scale, y = (point->photoY - photo.cy) * f.scale;
            f.x = point->modelX - cos(f.angle) * x + sin(f.angle) * y;
            f.y = point->modelY - sin(f.angle) * x - cos(f.angle) * y;
        }
    };
    const auto sparse = [](auto_fit::Shape shape) {
        if (shape.edge.size() <= 120) return shape;
        std::vector<auto_fit::Point> edge;
        for (size_t i = 0; i < 120; ++i) edge.push_back(shape.edge[i * shape.edge.size() / 120]);
        shape.edge = std::move(edge);
        return shape;
    };
    const auto a = sparse(photo), b = sparse(model);
    std::vector<Fit> grid;
    const double nominal = sqrt(static_cast<double>(model.area) / photo.area);
    for (int angle = -12; angle < 12; ++angle)
        for (int zoom = -4; zoom <= 4; ++zoom)
            for (int y = point ? 0 : -3; y <= (point ? 0 : 3); ++y)
                for (int x = point ? 0 : -3; x <= (point ? 0 : 3); ++x) {
                    Fit fit{nominal * exp(zoom * .11), angle * kPi / 12,
                        model.cx + x * model.span * .053, model.cy + y * model.span * .053};
                    centre(fit);
                    grid.push_back(fit);
                }
    concurrency::parallel_for(size_t(0), grid.size(), [&](size_t i) { grid[i].error = auto_fit::Score(a, b, grid[i]); });
    const auto better = [](const Fit& left, const Fit& right) { return left.error < right.error; };
    std::stable_sort(grid.begin(), grid.end(), better);
    const auto separate = [&](const Fit& f, const Fit& g) {
        return fabs(remainder(f.angle - g.angle, 2 * kPi)) >= .31 || fabs(log(f.scale / g.scale)) >= .19 ||
            hypot(f.x - g.x, f.y - g.y) >= model.span * .11;
    };
    std::vector<Fit> seeds;
    for (const auto& f : grid) {
        if (std::all_of(seeds.begin(), seeds.end(), [&](const Fit& g) { return separate(f, g); }))
            seeds.push_back(f);
        if (seeds.size() == 12) break;
    }
    concurrency::parallel_for(size_t(0), seeds.size(), [&](size_t i) {
        auto best = seeds[i];
        best.error = auto_fit::Score(photo, model, best);
        for (int level = 0; level < 6; ++level) {
            const double step = pow(.55, level);
            const Fit around = best;
            for (int angle = -1; angle <= 1; ++angle)
                for (int zoom = -1; zoom <= 1; ++zoom)
                    for (int y = point ? 0 : -1; y <= (point ? 0 : 1); ++y)
                        for (int x = point ? 0 : -1; x <= (point ? 0 : 1); ++x) {
                            Fit fit = around;
                            fit.scale *= exp(zoom * .055 * step);
                            fit.angle += angle * .14 * step;
                            fit.x += x * model.span * .03 * step;
                            fit.y += y * model.span * .03 * step;
                            centre(fit);
                            fit.error = auto_fit::Score(photo, model, fit);
                            if (better(fit, best)) best = fit;
                        }
        }
        seeds[i] = best;
    });
    std::stable_sort(seeds.begin(), seeds.end(), better);
    out.fit = seeds.front();
    for (const auto& candidate : seeds)
        if (separate(out.fit, candidate)) { out.rival = candidate.error; break; }
    out.overlap = Overlap(photo, model, out.fit);
    out.accepted = out.fit.error < .014 && out.overlap >= .86 &&
        out.rival > std::max(out.fit.error + .004, out.fit.error * 1.18);
    out.alternatives = std::move(seeds);
    return out;
}

}  // namespace auto_fit_subject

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

// A half sculpt can share one exterior outline with the reference. Fit the
// same side in both directions and anchor the vertical extent so an arm or
// shoulder alone cannot set the scale. The full subject still needs to fit
// between the top and bottom of the reference image.
struct BackProfileFit {
	auto_fit_profile::Pose pose;
	double error = 1;
	bool reliable = false;
};

static BackProfileFit FitBackProfile(const auto_fit_profile::Side& profile)
{
	using auto_fit_profile::P2;
	const double top = profile.model.front().y, bottom = profile.model.back().y;
	const double photoTop = profile.photo.front().y, photoBottom = profile.photo.back().y;
	if (photoTop <= 2 || photoBottom >= profile.photoNearest.h - 2) return {};
	const double height = bottom - top, photoHeight = photoBottom - photoTop;
	const double nominal = height / photoHeight;
	const auto middle = [](const std::vector<P2>& points) {
		std::vector<double> xs;
		for (const auto& p : points) xs.push_back(p.x);
		const auto median = xs.begin() + xs.size() / 2;
		std::nth_element(xs.begin(), median, xs.end());
		return P2{*median, (points.front().y + points.back().y) * .5};
	};
	const P2 modelCentre = middle(profile.model), photoCentre = middle(profile.photo);
	const auto poseOf = [&](const auto_fit::Fit& fit) {
		auto_fit_profile::Pose pose{fit.scale, fit.angle};
		const P2 centre = auto_fit_profile::Apply(pose, photoCentre);
		pose.tx = fit.x - centre.x;
		pose.ty = fit.y - centre.y;
		return pose;
	};
	const auto evaluate = [&](const auto_fit::Fit& fit, int samples, int* supported = nullptr) {
		if (fabs(log(fit.scale / nominal)) > .075 || fabs(fit.angle) > .18) return 1.0;
		const auto pose = poseOf(fit);
		const double limit = height * .04;
		const auto meanError = [&](const std::vector<P2>& points, bool fromModel, std::array<double, 4>& coverage) {
			double error = 0;
			const size_t count = std::min(points.size(), size_t(samples));
			std::array<int, 4> countByBand{};
			const double first = points.front().y, span = points.back().y - first;
			for (size_t i = 0; i < count; ++i) {
				const P2 p = points[i * (points.size() - 1) / (count - 1)];
				double distance;
				if (fromModel) {
					profile.photoNearest.Find(auto_fit_profile::Invert(pose, p), distance);
					distance *= pose.s;
				} else {
					profile.modelNearest.Find(auto_fit_profile::Apply(pose, p), distance);
				}
				const int band = std::min(3, int(4 * (p.y - first) / span));
				++countByBand[band];
				coverage[band] += distance <= height * .024;
				error += std::min(distance, limit);
			}
			for (int band = 0; band < 4; ++band) coverage[band] /= std::max(1, countByBand[band]);
			return error / count;
		};
		std::array<double, 4> fromModel{}, fromPhoto{};
		const double modelError = meanError(profile.model, true, fromModel);
		const double photoError = meanError(profile.photo, false, fromPhoto);
		const double topError = fabs(auto_fit_profile::Apply(pose, profile.photo.front()).y - top);
		const double bottomError = fabs(auto_fit_profile::Apply(pose, profile.photo.back()).y - bottom);
		if (supported && topError <= height * .025 && bottomError <= height * .025)
			for (int band = 0; band < 4; ++band)
				*supported += std::min(fromModel[band], fromPhoto[band]) >= .65;
		return (.5 * (modelError + photoError) + .24 * (topError + bottomError)) / height;
	};
	std::vector<auto_fit::Fit> grid;
	for (int z = -3; z <= 3; ++z)
		for (int turn = -4; turn <= 4; ++turn)
			for (int x = -4; x <= 4; ++x)
				for (int y = -3; y <= 3; ++y)
					grid.push_back({nominal * exp(z * .023), turn * .035,
						modelCentre.x + x * height * .026, modelCentre.y + y * height * .021});
	concurrency::parallel_for(size_t(0), grid.size(), [&](size_t i) { grid[i].error = evaluate(grid[i], 64); });
	const auto less = [](const auto_fit::Fit& a, const auto_fit::Fit& b) { return a.error < b.error; };
	std::stable_sort(grid.begin(), grid.end(), less);
	const auto apart = [height](const auto_fit::Fit& a, const auto_fit::Fit& b) {
		return hypot(a.x - b.x, a.y - b.y) > height * .045 ||
			fabs(log(a.scale / b.scale)) > .06 || fabs(a.angle - b.angle) > .075;
	};
	std::vector<auto_fit::Fit> seeds;
	for (const auto& fit : grid) {
		if (std::all_of(seeds.begin(), seeds.end(), [&](const auto& seed) { return apart(seed, fit); })) seeds.push_back(fit);
		if (seeds.size() == 8) break;
	}
	concurrency::parallel_for(size_t(0), seeds.size(), [&](size_t i) {
		const auto score = [&](const auto_fit::Fit& fit) { return -evaluate(fit, 160); };
		seeds[i] = auto_fit_features::MinimizeLocal(seeds[i], score, .072, height * .05, .09);
		seeds[i].error = evaluate(seeds[i], 256);
	});
	const auto best = *std::min_element(seeds.begin(), seeds.end(), less);
	double rival = 1;
	for (const auto& fit : seeds) if (apart(fit, best)) rival = std::min(rival, fit.error);
	int supported = 0;
	const double error = evaluate(best, 256, &supported);
	return {poseOf(best), error, supported >= 3 && error <= .018 && rival >= error + .002};
}

// Each Auto Fit's inputs, saved for replaying it offline with
// dll\test\AutoFitDepthTest.cpp (its "real saved depth" case), in
// Jef_Data\autofit_case\: case.bin, the canvas depth at every second document
// pixel as floats (the empty canvas written as 32608, the value the test
// takes as empty), case.txt, the camera, anchor, view and starting placement
// the test reads, and case.shape, the view's saved outline. The photo is
// named in case.txt and not copied. The last fit's case is kept; the one
// before as case_prev.*.
static void AutoFitSaveCase(const OverlayState& st, int slot, const std::string& path)
{
	if (gTesting || !LoggingOn() || !gDepth.ok || st.docW < 2 || st.docH < 2) return;
	const std::wstring dir = DataFolder() + L"autofit_case\\";
	CreateDirectoryW(dir.c_str(), nullptr);
	for (const wchar_t* ext : {L".bin", L".txt", L".shape"}) {
		const std::wstring now = dir + L"case" + ext, prev = dir + L"case_prev" + ext;
		DeleteFileW(prev.c_str()); MoveFileW(now.c_str(), prev.c_str());
	}
	const int fw = int(st.docW) / 2, fh = int(st.docH) / 2;
	std::vector<float> plane(size_t(fw) * fh, 32608.f);
	const size_t bytes = size_t(gDepth.w - 1) * gDepth.stride + kDepthTypeSize[gDepth.type];
	std::vector<unsigned char> row(bytes);
	for (int y = 0; y < fh; ++y) {
		const int by = 2 * y * gDepth.scale;
		if (by < 0 || by >= gDepth.h || !ReadOwn(gDepth.base + by * gDepth.pitch, row.data(), bytes)) continue;
		for (int x = 0; x < fw; ++x) {
			const int bx = 2 * x * gDepth.scale;
			if (bx < 0 || bx >= gDepth.w) continue;
			const double v = DepthValue(row.data() + size_t(bx) * gDepth.stride, gDepth.type);
			if (std::isfinite(v) && fabs(v) < 1e6 && !DepthSame(v, gDepth.bg) && !DepthSame(v, 32608))
				plane[size_t(y) * fw + x] = float(v);
		}
	}
	if (FILE* b = _wfopen((dir + L"case.bin").c_str(), L"wb")) { fwrite(plane.data(), 4, plane.size(), b); fclose(b); }
	const View& v = gViews[slot];
	if (FILE* s = _wfopen((dir + L"case.shape").c_str(), L"wb")) {
		fprintf(s, "%d %d %.9g %.9g %.9g\n", v.gw, v.gh, v.cell, v.u0, v.v0);
		if (!v.mask.empty()) fwrite(v.mask.data(), 1, v.mask.size(), s);
		fclose(s);
	}
	if (FILE* t = _wfopen((dir + L"case.txt").c_str(), L"wb")) {
		fprintf(t, "tick %lu\nsize %d %d\nslot %d\nzoom %.9g\npos %.9g %.9g\ndoc %.9g %.9g\nanchor %.9g %.9g\n",
			GetTickCount(), fw, fh, slot, st.ratio, st.px, st.py, st.docW, st.docH, st.ax, st.ay);
		fprintf(t, "off %.9g %.9g\nfix %.9g\nstart %.9g %.9g %.9g %.9g %.9g\npalette 0\nempty was %.9g, depth scale %d\n",
			st.offX, st.offY, st.fix, st.imgSX, st.imgSY, st.imgX, st.imgY, st.imgRot, gDepth.bg, gDepth.scale);
		fprintf(t, "photo %ls\n", ResolveImage(path).c_str());
		fclose(t);
	}
	if (FILE* f = OpenLog()) {
		fprintf(f, "%lu auto fit case saved for replay: autofit_case\\case.* (%d x %d depth, view %d)\n", GetTickCount(), fw, fh, slot);
		fclose(f);
	}
}

// The showing view's photo, read on ZBrush's thread by RSAutoFit before it
// sends WM_RS_AUTOFIT. WIC's WebP decoder fails to start on the overlay
// thread inside ZBrush (0x88982F8B, WINCODEC_ERR_COMPONENTINITIALIZEFAILURE;
// build 410's log), while on ZBrush's thread, where the image was loaded, it
// reads. JPEG and PNG, which GDI+ reads itself, read on either.
struct AutoFitPhoto {
	std::string path;                         // the view's image, as gOverlayPath
	std::vector<uint32_t> px;                 // WIC's pixels, under bitmap
	std::unique_ptr<Gdiplus::Bitmap> bitmap;  // null if it could not be read
	bool modelFramed = false;
};

static bool AutoFitModelBounds(const DepthBuffer& depth, RECT viewport, RECT& bounds);

static RECT AutoFitDepthViewport(int x0, int y0, int x1, int y1, double pixelsPerDoc)
{
	return {static_cast<LONG>(ceil(x0 / pixelsPerDoc)), static_cast<LONG>(ceil(y0 / pixelsPerDoc)),
		static_cast<LONG>(floor(x1 / pixelsPerDoc)), static_cast<LONG>(floor(y1 / pixelsPerDoc))};
}

// pressed: the photo as RSAutoFit read it; null (the tests) reads it here.
static int AutoFitOnOverlay(AutoFitPhoto* pressed)
{
	OverlayState st;
	AdjustState before;
	std::string path;
	std::wstring subjectPath;
	FitPointSelection guide;
	uint64_t project;
	int slot, iw, ih;
	{
		EnterCriticalSection(&gOverlayLock);
		st = gOverlay; before = AdjustNow(); slot = gActiveView;
		iw = gImgW; ih = gImgH; path = gOverlayPath;
		project = gReferenceProjectRevision;
		if (ReferenceCount(slot)) {
			const int id = ActiveMaskId(slot);
			subjectPath = auto_fit_subject::Path(slot, id);
			if (gFitPoint.ready && gFitPoint.slot == slot && gFitPoint.id == id && gFitPoint.project == project)
				guide = gFitPoint;
		}
		const int error = !st.visible ? -1 : gMode != 0 ? -2 :
			(slot < 0 || slot >= kDefaultView || gViewAway || iw < 1 || ih < 1 ||
				(gPanelFitSlot >= 0 && slot != gPanelFitSlot)) ? -3 : 0;
		LeaveCriticalSection(&gOverlayLock);
		if (error) return error;
	}
	const OverlayState live = st;
	const bool modelFramed = pressed && pressed->modelFramed;
	if (modelFramed) {
		st.offX = st.offY = 0;
		st.fix = 1;
	}
	if (gKeyShare.empty() || st.ratio <= 0 || live.fix <= 0 || st.pixelsPerDoc <= 0 || !AutoFitDepthReady(st)) return -4;
	if (modelFramed) {
		int x0, y0, x1, y1;
		ViewportRect(gKeyW, gKeyH, x0, y0, x1, y1);
		RECT bounds;
		if (!AutoFitModelBounds(gDepth, AutoFitDepthViewport(x0, y0, x1, y1, st.pixelsPerDoc), bounds))
			return -5;
	}
	AutoFitSaveCase(st, slot, path);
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
	const auto liveDepth = sampled;
	// The model as the canvas shows it now, before off-screen cells are
	// borrowed from the saved outline: most of it must be on screen. Build
	// 277, zoomed in close (the framing had not applied): 33379 cells
	// borrowed, and the features, seeing a sliver, found a meaningless
	// "perfect" match (gain .95, no rival) turned 98 degrees, and applied it.
	const size_t seenModel=std::count(sampled.begin(),sampled.end(),2);
	const size_t completed=modelFramed ? 0 : CompleteFitSilhouette(grid,gViews[slot],sampled);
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
	if (FILE* f=OpenLog()) {
		fprintf(f,"%lu auto fit silhouette: %d boundary cells, %d unknown, %zu completed from saved view %d\n",
			GetTickCount(),boundary,unseen,completed,slot);
		fclose(f);
	}
	if (FILE* f=OpenLog()) {
		fprintf(f,"%lu auto fit model on screen: %zu of %zu cells\n",GetTickCount(),seenModel,wholeModel);
		fclose(f);
	}
	if (boundary < 30 || seenModel < wholeModel/2 || (modelFramed && unseen > boundary * .08)) return -5;
	auto_fit::Clean(model.mask,model.w,model.h);
	if (!auto_fit::Prepare(model)) return -5;
	// Downsample before reading pixels, so very large photos don't allocate
	// a second full-resolution bitmap. q maps original photo pixels to these.
	// The photo could not be read (-6): which step, logged.
	auto unreadable = [&](const char* why, int status) {
		if (FILE* f=OpenLog()) {
			fprintf(f,"%lu auto fit: the photo could not be read: %s (GDI+ status %d, shown at %d x %d, thread %lu): %ls\n",
				GetTickCount(),why,status,iw,ih,GetCurrentThreadId(),ResolveImage(path).c_str());
			fclose(f);
		}
		return -6;
	};
	AutoFitPhoto own;
	if (!pressed) {
		own.path = path;
		own.bitmap = OpenBitmap(ResolveImage(path), own.px);
		pressed = &own;
	}
	// Another view's photo: the view changed after the press.
	if (pressed->path != path) return -9;
	Gdiplus::Bitmap* const opened = pressed->bitmap.get();
	if (!opened) return unreadable("not opened", -1);
	if (opened->GetWidth() != UINT(iw) || opened->GetHeight() != UINT(ih)) {
		char why[64];
		sprintf_s(why,"opened at %u x %u",opened->GetWidth(),opened->GetHeight());
		return unreadable(why,int(opened->GetLastStatus()));
	}
	const DWORD started = GetTickCount();
	const auto apply = [&](double finalScale, double finalX, double finalY, double finalAngle, double error) {
		if(!std::isfinite(finalScale) || finalScale<.001 || finalScale>10) return -7;
		EnterCriticalSection(&gOverlayLock);
		// Do not overwrite a newer manual placement or a changed view.
		if (gReferenceProjectRevision != project || gActiveView != slot || gViewAway || !(AdjustNow() == before) || !gOverlay.visible || gMode != 0 ||
			gOverlay.ratio != live.ratio || gOverlay.px != live.px || gOverlay.py != live.py ||
			gOverlay.offX != live.offX || gOverlay.offY != live.offY || gOverlay.fix != live.fix || gOverlayPath != path) {
			LeaveCriticalSection(&gOverlayLock); return -9;
		}
		const double degrees = finalAngle*180/kPi;
		AdjustState placement{finalScale,finalScale,finalX,finalY,degrees-360*floor((degrees+180)/360)};
		if (modelFramed) {
			// StoreAdjustToView rebases the live image into the snapped view.
			// Convert the fit from the snapped view into the live frame first.
			placement.sx /= live.fix;
			placement.sy /= live.fix;
			placement.x = live.ax + live.offX + (live.docW * .5 + placement.x - live.ax) / live.fix - live.docW * .5;
			placement.y = live.ay + live.offY + (live.docH * .5 + placement.y - live.ay) / live.fix - live.docH * .5;
		}
		if (placement == before) {
			LeaveCriticalSection(&gOverlayLock);
			return 1;
		}
		AdjustRemember(before);
		AdjustApply(placement);
		gAdjustDrag = 0;
		StoreAdjustToView(true); gRedrawPending = true;
		const auto applied=AdjustNow();
		LeaveCriticalSection(&gOverlayLock);
		if (FILE* f = OpenLog()) {
			fprintf(f,"%lu auto fit view %d: error %.6f, scale %.6f, x %.3f y %.3f turn %.3f, %lu ms, %u logical processors available\n",
				GetTickCount(),slot,error,applied.sx,applied.x,applied.y,applied.rot,GetTickCount()-started,std::thread::hardware_concurrency());
			fclose(f);
		}
		PostMessageW(gOverlayWnd,WM_RS_REDRAW,0,0);
		return 1;
	};
	Gdiplus::Bitmap& source = *opened;
	const double base = std::min(st.docW/iw,st.docH/ih);
	const auto subjectImage = subjectPath.empty() ? auto_fit_subject::Image{} : auto_fit_subject::ReadImage(source);
	if (guide.ready && guide.signature != subjectImage.signature) return -11;
	const auto savedMask = auto_fit_subject::Load(subjectPath, subjectImage);
	bool comparedPortraits = false;
	const auto checkPortrait = [&](const auto_fit_features::Field& photo, const auto_fit_features::Field& model,
		const auto_fit_subject::Mask* subject = nullptr) {
		const auto faces = auto_fit_portrait::Detect(photo, model);
		comparedPortraits = faces.photo.width >= 32 && faces.model.width >= 32;
		if (comparedPortraits && subject) {
			int covered = 0;
			for (int y = -1; y <= 1; ++y)
				for (int x = -1; x <= 1; ++x)
					covered += auto_fit_subject::Contains(*subject,
						(faces.photo.x + .5 + x * .15 * faces.photo.width) / photo.w,
						(faces.photo.y + .5 + y * .16 * faces.photo.height) / photo.h);
			if (covered < 5) return auto_fit_portrait::Result{};
		}
		const auto result = auto_fit_portrait::Match(photo, model, faces);
		if (comparedPortraits)
			if (FILE* f = OpenLog()) {
				fprintf(f, "%lu auto fit portrait: score %.4f rival %.4f validation %.4f regions %d %s, turn %.2f, alternate turn %.2f\n",
					GetTickCount(), result.score, result.rival, result.evidence.validationGain, result.evidence.supportedRegions,
					result.eyeAnchored ? "accepted by eye line and lower features" : result.accepted ? "accepted" : "declined",
					result.fit.angle * 180 / kPi, result.runnerUp.angle * 180 / kPi);
				fclose(f);
			}
		return result;
	};
	const auto featurePlacement = [&](const auto_fit::Fit& fit, double step, double photoQ) {
		const double origin = (floor(step * gDepth.scale * .5) + .5) / gDepth.scale - step * .5;
		const double ratio = st.ratio * st.fix;
		const double scale = fit.scale * photoQ * step / (base * ratio);
		return AdjustState{scale, scale,
			st.ax + st.offX + ((fit.x + .5) * step + origin - st.px) / ratio - st.docW * .5,
			st.ay + st.offY + ((fit.y + .5) * step + origin - st.py) / ratio - st.docH * .5, fit.angle};
	};
	if (slot == 0 && savedMask.guided && !guide.ready) {
		auto_fit_features::Field modelField, photoField;
		double step = 0, photoQ = 0;
		if (AutoFitFeatureModel(st, modelField, step) && AutoFitFeaturePhoto(source, photoField, photoQ)) {
			const auto portrait = checkPortrait(photoField, modelField, &savedMask);
			if (comparedPortraits) {
				// A saved mask identifies the subject. Its perimeter cannot
				// replace alignment of the face to an independently detected face.
				if (!portrait.accepted) return -11;
				const auto p = featurePlacement(portrait.fit, step, photoQ);
				return apply(p.sx, p.x, p.y, p.rot, portrait.fit.error);
			}
		}
	}
	const auto trySubject = [&](const auto_fit_subject::Mask& mask, bool saveMask) -> int {
		if (!auto_fit_subject::Usable(mask)) return -11;
		auto_fit::Shape subject, sculpt;
		subject.w = mask.w; subject.h = mask.h; subject.mask = mask.pixels;
		sculpt.w = grid.gw; sculpt.h = grid.gh;
		for (auto depth : liveDepth) sculpt.mask.push_back(depth == 2);
		if (!auto_fit::Prepare(subject) || !auto_fit::Prepare(sculpt)) return -11;
		if (guide.ready && !auto_fit_subject::Contains(mask, guide.photoX, guide.photoY)) return -11;
		const auto_fit_subject::Pair point{guide.photoX * mask.w - .5, guide.photoY * mask.h - .5,
			(st.ax + guide.modelX - grid.u0) / grid.cell - .5, (st.ay + guide.modelY - grid.v0) / grid.cell - .5};
		auto pose = auto_fit_subject::Match(subject, sculpt, guide.ready ? &point : nullptr);
		const double q = std::min(1.0, 256.0 / std::max(iw, ih));
		const auto placement = [&](const auto_fit::Fit& fit) {
			const double scale = fit.scale * grid.cell * q / (st.fix * base);
			const double dx = ((subject.cx + .5) / q - iw * .5) * base * scale;
			const double dy = ((subject.cy + .5) / q - ih * .5) * base * scale;
			const double x = st.ax + st.offX + (grid.u0 + (fit.x + .5) * grid.cell - st.ax - st.offX) / st.fix;
			const double y = st.ay + st.offY + (grid.v0 + (fit.y + .5) * grid.cell - st.ay - st.offY) / st.fix;
			return AdjustState{scale, scale, x - cos(fit.angle) * dx + sin(fit.angle) * dy - st.docW * .5,
				y - sin(fit.angle) * dx - cos(fit.angle) * dy - st.docH * .5, fit.angle};
		};
		// Independent interior features can distinguish similar outlines.
		// Every photo sample comes from inside the saved subject.
		if (!pose.accepted && !guide.ready && pose.fit.error < .044) {
			auto_fit_features::Field modelField, photoField;
			double step = 0, photoQ = 0;
			if (AutoFitFeatureModel(st, modelField, step) && AutoFitFeaturePhoto(source, photoField, photoQ)) {
				for (int y = 0; y < photoField.h; ++y)
					for (int x = 0; x < photoField.w; ++x)
						if (!auto_fit_subject::Contains(mask, (x + .5) / photoField.w, (y + .5) / photoField.h))
							photoField.dx[y * photoField.w + x] = photoField.dy[y * photoField.w + x] = 0;
				const double origin = (floor(step * gDepth.scale * .5) + .5) / gDepth.scale - step * .5;
				double best = 0, rival = 0;
				auto_fit::Fit winner;
				for (const auto& candidate : pose.alternatives) {
					if (candidate.error > pose.fit.error + .018 || auto_fit_subject::Overlap(subject, sculpt, candidate) < .70) continue;
					const auto p = placement(candidate);
					const double r = st.ratio * st.fix;
					const auto_fit::Fit feature{base * p.sx * r / (photoQ * step), p.rot,
						(st.px + r * (st.docW * .5 + p.x - st.ax - st.offX) - origin) / step - .5,
						(st.py + r * (st.docH * .5 + p.y - st.ay - st.offY) - origin) / step - .5};
					const auto evidence = auto_fit_features::Assess(photoField, modelField, feature);
					if (!evidence.reliable || evidence.supportedRegions < 3 || evidence.validationGain < .22) continue;
					const double lead = evidence.validationGain;
					if (lead > best) { rival = best; best = lead; winner = candidate; }
					else rival = std::max(rival, lead);
				}
				if (best >= .26 && best > std::max(rival + .06, rival * 1.25)) {
					pose.fit = winner;
					pose.overlap = auto_fit_subject::Overlap(subject, sculpt, winner);
					pose.accepted = true;
				}
			}
		}
		if (FILE* log = OpenLog()) {
			fprintf(log, "%lu auto fit subject mask: view %d, %s depth outline %.5f, alternate %.5f, overlap %.3f, %s\n",
				GetTickCount(), slot, guide.ready ? "point-guided" : mask.guided ? "guided" : "automatic",
				pose.fit.error, pose.rival, pose.overlap, pose.accepted ? "accepted" : "uncertain");
			fclose(log);
		}
		if (!pose.accepted) return -11;
		const auto p = placement(pose.fit);
		const int result = apply(p.sx, p.x, p.y, p.rot, pose.fit.error);
		if (result == 1 && saveMask && gReferenceProjectRevision == project)
			auto_fit_subject::Save(subjectPath, mask);
		return result;
	};
	const auto tryAutomaticSubject = [&]() -> int {
		if (subjectPath.empty()) return -7;
		const bool hasMask = auto_fit_subject::Usable(savedMask);
		if (hasMask) return trySubject(savedMask, false);
		const auto automatic = auto_fit_subject::Segment(subjectImage, {});
		const int result = trySubject(automatic, true);
		if (result != -11 || subjectImage.transparent) return result;
		const auto centred = auto_fit_subject::Segment(subjectImage, {}, false);
		return centred.pixels == automatic.pixels ? result : trySubject(centred, true);
	};
	if (guide.ready || savedMask.guided)
		return tryAutomaticSubject();
	const double q = std::min(1.0,320.0/std::max(iw,ih));
	const int pw = std::max(8,int(ceil(iw*q))), ph = std::max(8,int(ceil(ih*q)));
	Gdiplus::Bitmap thumbnail(pw,ph,PixelFormat24bppRGB);
	{
		Gdiplus::Graphics graphics(&thumbnail);
		graphics.Clear(Gdiplus::Color(255,255,255));
		if (!DrawResampled(graphics,source,iw*q,ih*q)) return unreadable("not resampled",int(graphics.GetLastStatus()));
	}
	Gdiplus::BitmapData bits;
	Gdiplus::Rect rect(0,0,pw,ph);
	const Gdiplus::Status locked = thumbnail.LockBits(&rect,Gdiplus::ImageLockModeRead,PixelFormat24bppRGB,&bits);
	if (locked != Gdiplus::Ok) return unreadable("thumbnail not readable",int(locked));
	std::vector<unsigned char> pixels(size_t(pw)*ph*3);
	for (int y=0;y<ph;++y) memcpy(pixels.data()+size_t(y)*pw*3,static_cast<BYTE*>(bits.Scan0)+y*bits.Stride,pw*3);
	thumbnail.UnlockBits(&bits);
	auto_fit::Shape photo;
	const bool photoShape=auto_fit::Photo(pixels,pw,ph,photo);
	if(!photoShape) { photo.cx=(pw-1)*.5; photo.cy=(ph-1)*.5; }
	const double angle = st.imgRot*kPi/180, c = cos(angle), s = sin(angle);
	const double fx = ((photo.cx+0.5)/q-iw*0.5)*base*st.imgSX;
	const double fy = ((photo.cy+0.5)/q-ih*0.5)*base*st.imgSY;
	auto_fit::Fit initial;
	initial.scale = base*sqrt(st.imgSX*st.imgSY)*st.fix/q/grid.cell;
	initial.angle = angle;
	initial.x = (st.ax+st.offX+st.fix*(st.docW*0.5+st.imgX+c*fx-s*fy-st.ax-st.offX)-grid.u0)/grid.cell-0.5;
	initial.y = (st.ay+st.offY+st.fix*(st.docH*0.5+st.imgY+s*fx+c*fy-st.ay-st.offY)-grid.v0)/grid.cell-0.5;
	const auto_fit::Fit neutral{base * st.fix / (q * grid.cell), 0, model.cx, model.cy};
	const auto_fit::Fit fit = photoShape ? auto_fit::Search(photo,model) : neutral;
	if (FILE* f=OpenLog()) {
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
	// How far the whole-model fit's evidence leads the best clearly different
	// placement (gain over the far rival), when it has reliable evidence of
	// at least .32 but fell short of the 1.45x that makes it distinct; 0 when
	// it has none. The partial-model search replaces it only with a result
	// that leads its own rival by more.
	double wholeLead=0;
	double wholeScale=0,wholeX=0,wholeY=0,wholeAngle=0;  // its placement, as the final values take it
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
			if(FILE* f=OpenLog()) {
				fprintf(f,"%lu auto fit exterior geometry: parts %d score %.6f reliable %d scale %.6f centre %.3f %.3f turn %.3f\n",
					GetTickCount(),geometry.parts,geometry.score,geometry.reliable?1:0,geometry.fit.scale,geometry.fit.x,geometry.fit.y,geometry.fit.angle*180/kPi);
				fclose(f);
			}
		}
		// Timing (build 483): one run held ZBrush 11.8 s between the basins and
		// the starting-placement evidence, a stretch that took 32 ms on the same
		// inputs the run before. Each step's time, and the log writes', is logged.
		LARGE_INTEGER stageFreq,stageAt,stageNow;
		QueryPerformanceFrequency(&stageFreq);
		const auto stageMs=[&]() {
			QueryPerformanceCounter(&stageNow);
			const double ms=double(stageNow.QuadPart-stageAt.QuadPart)*1000.0/double(stageFreq.QuadPart);
			stageAt=stageNow;
			return ms;
		};
		QueryPerformanceCounter(&stageAt);
		if(FILE* f=OpenLog()) {
			fprintf(f,"%lu auto fit edge-profile refinement: turn %.3f -> %.3f scale %.6f -> %.6f centre %.3f %.3f -> %.3f %.3f\n",
				GetTickCount(),refinement.before.angle*180/kPi,refinement.after.angle*180/kPi,refinement.before.scale,refinement.after.scale,
				refinement.before.x,refinement.before.y,refinement.after.x,refinement.after.y);
			const auto& t=refinement.ms;
			fprintf(f,"%lu auto fit search times: pyramid %.0f ms, coarse grid %.0f, basins %.0f, passes %.0f, simplex %.0f, turn %.0f, outline recovery %.0f, profiles %.0f, start check %.0f\n",
				GetTickCount(),t[0],t[1],t[2],t[3],t[4],t[5],t[6],t[7],t[8]);
			for(const auto& b:refinement.basins)
				fprintf(f,"%lu auto fit basin: score %.4f gain %.4f validation %.4f regions %d reliable %d, scale %.4f turn %.2f centre %.1f %.1f\n",
					GetTickCount(),b.score,b.evidence.gain,b.evidence.validationGain,b.evidence.supportedRegions,b.evidence.reliable?1:0,
					b.fit.scale,b.fit.angle*180/kPi,b.fit.x,b.fit.y);
			fclose(f);
		}
		const double msBasinLog=stageMs();
		const double confidence=auto_fit_features::Score(photoFeatures,auto_fit_features::Samples(modelFeatures),registered,1,false);
		const double msConfidence=stageMs();
		const auto evidence=auto_fit_features::Assess(photoFeatures,modelFeatures,registered);
		const double msEvidence=stageMs();
		{
			// Diagnostic (not deciding): the same evidence at the placement
			// Auto Fit started from.
			auto_fit::Fit current;
			current.scale=base*sqrt(st.imgSX*st.imgSY)*st.ratio*st.fix/(featureQ*docStep);
			current.angle=st.imgRot*kPi/180;
			current.x=(st.px+st.ratio*st.fix*(st.docW*.5+st.imgX-st.ax-st.offX)-featureOrigin)/docStep-.5;
			current.y=(st.py+st.ratio*st.fix*(st.docH*.5+st.imgY-st.ay-st.offY)-featureOrigin)/docStep-.5;
			const auto atCurrent=auto_fit_features::Assess(photoFeatures,modelFeatures,current);
			const double msStartEvidence=stageMs();
			const double startScore=auto_fit_features::Score(photoFeatures,auto_fit_features::Samples(modelFeatures),current,1,false);
			const double msStartScore=stageMs();
			FILE* f=OpenLog();
			const double msOpen=stageMs();
			if(f) {
				fprintf(f,"%lu auto fit evidence at the starting placement: score %.6f gain %.6f validation %.6f coverage %.3f regions %d reliable %d outline gain %.6f peaks %.6f %.6f (scale %.6f centre %.3f %.3f turn %.3f)\n",
					GetTickCount(),startScore,
					atCurrent.gain,atCurrent.validationGain,atCurrent.coverage,atCurrent.supportedRegions,atCurrent.reliable?1:0,
					atCurrent.outlineGain,atCurrent.outlinePeak,atCurrent.featurePeak,current.scale,current.x,current.y,st.imgRot);
				fclose(f);
			}
			const double msWrite=stageMs();
			if(FILE* t=OpenLog()) {
				fprintf(t,"%lu auto fit stage times: basin log %.1f ms, confidence %.1f ms, evidence %.1f ms, starting evidence %.1f ms, starting score %.1f ms, log open %.1f ms, log write %.1f ms\n",
					GetTickCount(),msBasinLog,msConfidence,msEvidence,msStartEvidence,msStartScore,msOpen,msWrite);
				fclose(t);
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
		if(evidence.reliable && evidence.gain>=.32)
			wholeLead=rival>0 ? evidence.gain/rival : 1e9;
		if(FILE* f=OpenLog()) {
			fprintf(f,"%lu auto fit whole-model gradients (pyramid search): score %.6f confidence %.6f (seed %.6f), %s, scale %.6f angle %.3f centre %.3f %.3f\n",
				GetTickCount(),1-registered.error,confidence,auto_fit_features::Score(photoFeatures,auto_fit_features::Samples(modelFeatures),seed),
				featureFit?"accepted":"not enough evidence",registered.scale,registered.angle*180/kPi,registered.x,registered.y);
			fclose(f);
		}
		if(FILE* f=OpenLog()) {
			fprintf(f,"%lu auto fit independent evidence: gain %.6f validation %.6f coverage %.3f regions %d reliable %d, best far rival gain %.6f, distinct %d\n",
				GetTickCount(),evidence.gain,evidence.validationGain,evidence.coverage,evidence.supportedRegions,evidence.reliable?1:0,rival,distinct?1:0);
			fprintf(f,"%lu auto fit outline evidence: gain %.6f outline peak %.6f interior peak %.6f\n",
				GetTickCount(),evidence.outlineGain,evidence.outlinePeak,evidence.featurePeak);
			fclose(f);
		}
		if (!featureFit && slot == 0) {
			const auto portrait = checkPortrait(photoFeatures, modelFeatures);
			if (portrait.accepted) {
				registered = portrait.fit;
				featureFit = featureEvidence = true;
			} else if (comparedPortraits)
				return -11;
		}
		const auto p = featurePlacement(registered, docStep, featureQ);
		wholeScale=p.sx;
		wholeAngle=p.rot;
		wholeX=p.x;
		wholeY=p.y;
		if(featureFit) {
			finalScale=wholeScale;
			finalAngle=wholeAngle;
			finalX=wholeX;
			finalY=wholeY;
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
		const bool sideView = slot == 2 || slot == 3;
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
			if (FILE* f=OpenLog()) {
				fprintf(f,"%lu auto fit outline profile: side %d coverage %.3f (current %.3f%s), scale %.6f x %.3f y %.3f turn %.3f, %s, %lu ms; band stage coverage %.3f scale %.6f x %.3f y %.3f turn %.3f\n",
					GetTickCount(),best.side,best.coverage,current,currentValid?"":" invalid",ps,px,py,pa*180/kPi,
					useProfile?"used":"not used",GetTickCount()-profileStarted,best.globalCoverage,gs,gx,gy,ga*180/kPi);
				fclose(f);
			}
			if (useProfile) { finalScale=ps; finalX=px; finalY=py; finalAngle=pa; featureFit=true; }
		}
		if (slot == 1 && !featureFit && featureJudged && run.photoOutline && unseen <= boundary * .08) {
			BackProfileFit best;
			for (int i = 0; i < 2; ++i) if (run.ready[i]) {
				const auto side = FitBackProfile(run.sides[i]);
				if (side.reliable && side.error < best.error) best = side;
			}
			if (FILE* f = OpenLog()) {
				fprintf(f, "%lu auto fit Back profile: error %.6f, %s\n", GetTickCount(), best.error,
					best.reliable ? "accepted" : "uncertain");
				fclose(f);
			}
			if (best.reliable) {
				AutoFitProfilePlacement(st, run, best.pose, finalScale, finalX, finalY, finalAngle);
				featureFit = true;
			}
		}
		// Outline-based matches need an outline. On random noise the
		// exterior geometry (Dafoe Right: reliable 1, score .697) and the
		// silhouette fallback (DeathClaw side: error .027 < .035) both
		// "matched"; neither had independent feature evidence. Without
		// figure/ground in the photo, only a fit with that evidence stands.
		if (!run.photoOutline && !featureEvidence) {
			if (FILE* f=OpenLog()) {
				fprintf(f,"%lu auto fit rejected: the photo has no figure/ground outline and no independent feature evidence\n",GetTickCount());
				fclose(f);
			}
			return tryAutomaticSubject();
		}
	}
	// Features judged and were ambiguous: the model may be only part of the
	// subject (AutoFit.h, PartialSearch). Used when its best placement is
	// distinct from every clearly different one, and more distinct than the
	// whole-model fit was (wholeLead). 2023, build 378, Dafoe Front: the
	// whole-model fit found the same placement as builds 356-364 (gain .469)
	// but a far basin turned 125 degrees reached .334 (1.41x, under 1.45),
	// and a partial placement only 1.10x ahead of its rival replaced it,
	// badly wrong (y -16 for -67).
	// On Back, a one-sided outline can line up with part of the reference
	// even when the shared landmarks disagree. Let the subject-mask fallback
	// check overlap in both directions when Back's features are ambiguous.
	if(slot != 1 && !featureFit && featureJudged && photoShape && unseen<=boundary*.08) {
		const DWORD partialStarted=GetTickCount();
		const auto partial=auto_fit::PartialSearch(photo,auto_fit::PartialPrepare(model));
		const double partialLead=partial.rival/std::max(1e-9,partial.score);
		const bool distinct=std::isfinite(partial.score) && partial.score<1 && partialLead>=1.1 && partialLead>wholeLead;
		const double ps=partial.fit.scale*grid.cell*q/st.fix/base;
		const double pdx=((photo.cx+0.5)/q-iw*0.5)*base*ps, pdy=((photo.cy+0.5)/q-ih*0.5)*base*ps;
		const double pc=cos(partial.fit.angle), pn=sin(partial.fit.angle);
		const double pux=grid.u0+(partial.fit.x+0.5)*grid.cell, puy=grid.v0+(partial.fit.y+0.5)*grid.cell;
		const double pcx=st.ax+st.offX+(pux-st.ax-st.offX)/st.fix-pc*pdx+pn*pdy;
		const double pcy=st.ay+st.offY+(puy-st.ay-st.offY)/st.fix-pn*pdx-pc*pdy;
		if (FILE* f=OpenLog()) {
			fprintf(f,"%lu auto fit partial model: score %.4f rival %.4f (%.2fx), %s, scale %.6f x %.3f y %.3f turn %.3f, %lu ms\n",
				GetTickCount(),partial.score,partial.rival,partial.rival/std::max(1e-9,partial.score),distinct?"used":"not distinct",
				ps,pcx-st.docW*.5,pcy-st.docH*.5,partial.fit.angle*180/kPi,GetTickCount()-partialStarted);
			fclose(f);
		}
		if(distinct && std::isfinite(ps) && ps>.001 && ps<10) {
			finalScale=ps; finalX=pcx-st.docW*.5; finalY=pcy-st.docH*.5; finalAngle=partial.fit.angle; featureFit=true;
		} else if(wholeLead>0 && wholeLead>partialLead && std::isfinite(wholeScale) && wholeScale>.001 && wholeScale<10) {
			// The whole-model fit leads its rival by more than the partial
			// placement leads its own: the better-supported of the two.
			finalScale=wholeScale; finalX=wholeX; finalY=wholeY; finalAngle=wholeAngle; featureFit=true;
			if (FILE* f=OpenLog()) {
				fprintf(f,"%lu auto fit whole-model fit kept: it leads its rival %.2fx, the partial placement %.2fx\n",GetTickCount(),wholeLead,partialLead);
				fclose(f);
			}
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
		if (FILE* f=OpenLog()) {
			fprintf(f,"%lu auto fit rejected: no distinct feature fit%s\n",GetTickCount(),featureJudged?" (features judged and were ambiguous, so the silhouette alone is not used)":"");
			fclose(f);
		}
		return tryAutomaticSubject();
	}
	return apply(finalScale, finalX, finalY, finalAngle, fit.error);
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
		InvalidateCanvas(kRepaintAutoFit);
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
	if (FILE* f = OpenLog()) {
		fprintf(f, "%lu auto fit framing: %s after %lu ms, %d repaints, %.1f%% of the viewport neither model nor background\n",
			GetTickCount(), good >= 2 ? "settled" : "did not settle", GetTickCount() - t0, tries, 100 * share);
		fclose(f);
	}
	return good >= 2 ? 1 : 0;
}

// Bounds of the visible model in the probe's depth plane. A model touching
// the viewport edge needs a wider probe before these bounds can frame it.
static bool AutoFitModelBounds(const DepthBuffer& depth, RECT viewport, RECT& bounds)
{
	if (!depth.ok || depth.scale != 1 || depth.stride == 0)
		return false;
	viewport.left = std::clamp(viewport.left, 0L, static_cast<LONG>(depth.w));
	viewport.right = std::clamp(viewport.right, 0L, static_cast<LONG>(depth.w));
	viewport.top = std::clamp(viewport.top, 0L, static_cast<LONG>(depth.h));
	viewport.bottom = std::clamp(viewport.bottom, 0L, static_cast<LONG>(depth.h));
	const int w = viewport.right - viewport.left, h = viewport.bottom - viewport.top;
	if (w < 16 || h < 16)
		return false;
	const int step = std::max(1, (std::max(w, h) + 2047) / 2048);
	std::vector<unsigned char> row(static_cast<size_t>(w - 1) * depth.stride + kDepthTypeSize[depth.type]);
	bounds = {viewport.right, viewport.bottom, viewport.left, viewport.top};
	for (LONG y = viewport.top; y < viewport.bottom; y += step) {
		const uintptr_t start = depth.base + y * depth.pitch + viewport.left * depth.stride;
		if (!ReadOwn(start, row.data(), row.size()))
			return false;
		for (int x = 0; x < w; x += step) {
			const double z = DepthValue(row.data() + x * depth.stride, depth.type);
			if (!std::isfinite(z) || fabs(z) >= 1e6 || DepthSame(z, depth.bg))
				continue;
			bounds.left = std::min(bounds.left, viewport.left + x);
			bounds.top = std::min(bounds.top, y);
			bounds.right = std::max(bounds.right, viewport.left + x + step);
			bounds.bottom = y + step;
		}
	}
	return bounds.right - bounds.left >= 8 && bounds.bottom - bounds.top >= 8 &&
		bounds.left > viewport.left && bounds.top > viewport.top &&
		bounds.right < viewport.right && bounds.bottom < viewport.bottom;
}

// "probe ratio" centres a wide capture with a fixed zoom from the view's
// original anchor. "model scale x y" waits for that camera, then frames
// only the live model's depth. "1" and "2" read the target camera position.
// "done" resumes the view tracking jobs once the camera has been restored.
ZFUNC RSAutoFitFrame(char* text, double, char*, int, char*, int, char**)
{
	static double frame[3] = {-1, -1, -1};
	if (!text)
		return -4;
	if (strcmp(text, "done") == 0) {
		gAutoFitCapturing = false;
		return 1;
	}
	if (strcmp(text, "1") == 0 || strcmp(text, "2") == 0)
		return static_cast<float>(frame[text[0] - '0']);
	frame[0] = frame[1] = frame[2] = -1;
	double probe = 0, want[3];
	const bool probing = sscanf(text, "probe %lf", &probe) == 1 && probe > 0 && probe <= 1;
	if (!probing) {
		if (sscanf(text, "model %lf %lf %lf", &want[0], &want[1], &want[2]) != 3)
			return -4;
		if (!SettleFramedView(want))
			return -10;
	}
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	const OverlayState st = gOverlay;
	const double anchor = gAnchorScale;
	const double k = st.pixelsPerDoc;
	int vx0, vy0, vx1, vy1;
	ViewportRect(static_cast<int>(st.docW * k + 0.5), static_cast<int>(st.docH * k + 0.5), vx0, vy0, vx1, vy1);
	LeaveCriticalSection(&gOverlayLock);
	if (!st.visible || k <= 0 || anchor <= 0 || st.ratio <= 0)
		return -4;
	const double cw = (vx1 - vx0) / k, ch = (vy1 - vy0) / k;
	if (cw < 16 || ch < 16)
		return -4;
	const double centreX = (vx0 + vx1) * .5 / k, centreY = (vy0 + vy1) * .5 / k;
	if (probing) {
		gAutoFitCapturing = true;
		frame[0] = anchor * probe;
		frame[1] = centreX;
		frame[2] = centreY;
		return static_cast<float>(frame[0]);
	}
	const RECT viewport = AutoFitDepthViewport(vx0, vy0, vx1, vy1, k);
	RECT bounds;
	const DepthBuffer depth = ReadNativeDepth();
	if (!depth.ok)
		return -4;
	if (!AutoFitModelBounds(depth, viewport, bounds))
		return -5;
	const double width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
	const double zoom = .90 * std::min(cw / width, ch / height);
	frame[0] = st.ratio * zoom * anchor;
	frame[1] = centreX - zoom * ((bounds.left + bounds.right) * .5 - st.px);
	frame[2] = centreY - zoom * ((bounds.top + bounds.bottom) * .5 - st.py);
	if (FILE* f = OpenLog()) {
		fprintf(f, "%lu auto fit framing: model %.1f x %.1f at probe ratio %.4f, canvas %.1f x %.1f, scale %.4f at %.2f %.2f\n",
			GetTickCount(), width, height, st.ratio, cw, ch, frame[0], frame[1], frame[2]);
		fclose(f);
	}
	return static_cast<float>(frame[0]);
}

ZFUNC RSAutoFit(char* text, double, char*, int, char*, int, char**)
{
	if (!gOverlayWnd) return -1;
	double want[3];
	const bool modelFramed = text && sscanf(text, "model %lf %lf %lf", &want[0], &want[1], &want[2]) == 3;
	if ((modelFramed || (text && sscanf(text, "framed %lf %lf %lf", &want[0], &want[1], &want[2]) == 3)) && !SettleFramedView(want))
		return -10;
	// The photo read here, on ZBrush's thread (AutoFitPhoto says why), and
	// handed to the fit on the overlay thread.
	AutoFitPhoto photo;
	photo.modelFramed = modelFramed;
	EnterCriticalSection(&gOverlayLock);
	photo.path = gOverlayPath;
	LeaveCriticalSection(&gOverlayLock);
	if (!photo.path.empty())
		photo.bitmap = OpenBitmap(ResolveImage(photo.path), photo.px);
	return static_cast<float>(SendMessageW(gOverlayWnd,WM_RS_AUTOFIT,0,reinterpret_cast<LPARAM>(&photo)));
}

// text: "1" turns Adjust Image on, "0" off (keeping the image's size and
// place for the showing view), "2" only checks whether it could go on, "3"
// (Reset) turns it off and puts every view's image back to fitted and
// centred and resets the PureRef panel width. Returns 1, 0 if no image is showing, -1 if the overlay is not on,
// -2 in PureRef.
ZFUNC RSAdjust(char* text, double, char*, int, char*, int, char**)
{
	const int req = text ? atoi(text) : 0;
	const bool on = req == 1 || req == 2;
	if (req == 3) {
		EnsureLock();
		EnterCriticalSection(&gOverlayLock);
		LoadViews();
		LoadDisplay();
		// A queued divider release must not restore the old width after Reset.
		gPanelPreview = 0;
		if (gPureRefWidth.exchange(kDefaultPanelWidth) != kDefaultPanelWidth)
			SaveDisplay();
		gAdjust = false;
		gAdjustDrag = 0;
		ClearAdjustHint();
		for (View& v : gViews) {
			v.imgSX = v.imgSY = 1;
			v.imgX = v.imgY = v.imgRot = 0;
			v.manualBeforeAutoFit.reset();
			v.undo.clear();
			v.redo.clear();
		}
		for (ReferenceSet& refs : gReferences)
			for (View& v : refs.entries) {
				v.imgSX = v.imgSY = 1;
				v.imgX = v.imgY = v.imgRot = 0;
				v.manualBeforeAutoFit.reset();
				v.undo.clear();
				v.redo.clear();
			}
		gOverlay.imgSX = gOverlay.imgSY = 1;
		gOverlay.imgX = gOverlay.imgY = gOverlay.imgRot = 0;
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
		ClearAdjustHint();
		return -1;
	}
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	float result = 1;
	if (on && gMode != 0) {
		result = -2;
	} else if (on && (gActiveView < 0 || gImgW <= 0)) {
		result = 0;
	} else if (req == 2) {
		result = 1;
	} else {
		if (!on && gAdjust)
			FinishAdjustDrag();
		gAdjust = on;
		gAdjustDrag = 0;
		gRedrawPending = true;
		if (!on)
			ClearAdjustHint();
	}
	LeaveCriticalSection(&gOverlayLock);
	PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	if (req == 1 && result == 1)
		ShowAdjustHint();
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
	const int idle = showing ? -1 : ImageAdjustView();
	if (!showing && idle >= 0 && field) {
		View& v = gViews[idle];
		double* vf = field == &gOverlay.imgSX ? &v.imgSX : field == &gOverlay.imgSY ? &v.imgSY : turn ? &v.imgRot : field == &gOverlay.imgX ? &v.imgX : &v.imgY;
		if (n == 2) {
			const double was = *vf;
			*vf = ImagePlacementValue(value, unit, turn, shift);
			if (*vf != was) {
				v.manualBeforeAutoFit.reset();
				SaveViews();
			}
			if (FILE* f = OpenLog()) {
				fprintf(f, "%lu image typed into %s: %g (was %g); view %d (not showing) now width %.4f height %.4f x %.2f y %.2f turn %.3f\n", GetTickCount(), name,
					value, was * unit, idle, 100 * v.imgSX, 100 * v.imgSY, v.imgX, v.imgY, v.imgRot);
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
		*field = ImagePlacementValue(value, unit, turn, shift);
		// Each typed value in the log, with the input it came from (a user
		// found the Front image's Height at 20.87, the X they had typed, and
		// nothing showed which input had taken it).
		if (FILE* f = OpenLog()) {
			const AdjustState a = AdjustNow();
			fprintf(f, "%lu image typed into %s: %g (was %g); view %d now width %.4f height %.4f x %.2f y %.2f turn %.3f\n", GetTickCount(), name, value,
				shift ? (field == &gOverlay.imgX ? before.x : before.y) : turn ? before.rot : 100 * (field == &gOverlay.imgSX ? before.sx : before.sy),
				gActiveView, 100 * a.sx, 100 * a.sy, a.x, a.y, a.rot);
			fclose(f);
		}
		if (!(AdjustNow() == before)) {
			AdjustRemember(before);
			SaveAdjustToView();
		}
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
		SetCameraSnapped(SnappedViewSlot(codes) >= 0);
		gViewAway = true;
		result = ViewTickCodes(codes);
		RotSettleHere();
	} else if (strcmp(mode, "slot") == 0 || strcmp(mode, "fit") == 0) {
		// The actual camera slot, or the legacy reference at that roll for fitting.
		LoadViews();
		result = strcmp(mode, "fit") == 0 ? ReferenceSlotForCodes(codes) : SnappedViewSlot(codes);
		// Auto Fit All's view check: what was read when no view matched.
		double pos[3], sc[3], m[9];
		if (result < 0 && gFitBatch.mode >= 0) {
			char line[320];
			if (gNativeOk && zbn::Camera(pos, sc, m))
				sprintf_s(line, "view check: no view, camera matrix %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f, code %d",
					m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], RotCode(m));
			else
				sprintf_s(line, "view check: no view, camera not read (native %d)", gNativeOk ? 1 : 0);
			ProjectLog(line, L"");
		}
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

// Diagnostics for Auto Fit All's view turns. text: a label (the script puts
// ZBrush's TransformGet values in it). Logs the camera block as Jef reads it
// from memory: position, scale, the raw rotation-times-scale matrix, the
// normalised matrix, its view code and snapped view, the projection, the
// document's view fields, and every float of the camera block from the
// position to past the matrix (to see which copies ZBrush changed). Returns
// the snapped view (0-39), -1 none, -2 not read.
static int CompatEditMode();
ZFUNC RSLogCamera(char* text, double, char*, int, char*, int, char**)
{
	const auto& s = zbn::S();
	const uintptr_t d = gNativeOk ? zbn::Doc() : 0;
	float p[3] = {}, sc[3] = {}, raw[9] = {};
	const bool read = d && s.oCamPos && s.oCamScale && zbn::Get(d + s.oCamPos, p) && zbn::Get(d + s.oCamScale, sc) &&
		zbn::Get(d + s.CamRot(), raw);
	double pos[3] = {}, scl[3] = {}, m[9] = {};
	const bool camera = read && zbn::Camera(pos, scl, m);
	const int code = camera ? RotCode(m) : -2;
	const int slot = camera ? SnappedViewSlot(code >= 0 ? std::vector<int>{code} : std::vector<int>()) : -2;
	zbn::ViewMap v;
	const bool view = gNativeOk && zbn::View(v);
	char line[1400];
	int n = sprintf_s(line, "camera [%.240s]: read %d valid %d pos %.3f %.3f %.3f scale %.4f %.4f %.4f; raw %.4f %.4f %.4f / %.4f %.4f %.4f / %.4f %.4f %.4f; "
		"unit %.4f %.4f %.4f / %.4f %.4f %.4f / %.4f %.4f %.4f; code %d slot %d; projection %d; view %d zoom %.5f origin %.2f %.2f; edit %d; batch %d next %d",
		text ? text : "", read ? 1 : 0, camera ? 1 : 0, p[0], p[1], p[2], sc[0], sc[1], sc[2],
		raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7], raw[8],
		m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], code, slot, ProjectionState(),
		view ? 1 : 0, v.zoom, v.ox, v.oy, CompatEditMode(), gFitBatch.mode, static_cast<int>(gFitBatch.next));
	ProjectLog(line, L"");
	// The camera block's floats, from the position to 0x40 past the matrix.
	if (d && s.oCamPos && s.CamRot() > s.oCamPos) {
		const uint32_t end = s.CamRot() + 36 + 0x40;
		std::string block = "camera block +0x" + [&] { char h[16]; sprintf_s(h, "%x", s.oCamPos); return std::string(h); }() + ":";
		for (uint32_t at = s.oCamPos; at < end && at < s.oCamPos + 0x200; at += 4) {
			float f = 0;
			char item[32];
			if (zbn::Get(d + at, f))
				sprintf_s(item, " %.4g", f);
			else
				strcpy_s(item, " ?");
			block += item;
		}
		ProjectLog(block.c_str(), L"");
	}
	(void)n;
	return static_cast<float>(slot);
}

// Auto Fit's view turn. ZBrush keeps the camera as a view direction plus a
// roll, and builds the matrix by splitting the direction into a pitch and a
// yaw (2023: sub_140A3F690, pitch = atan2(y, -z)). TransformSet with no
// matching TransformGet in its history computes the direction from rx, ry
// and takes the roll from rz, so for Back, Right and Left a roll of 0 comes
// out upside down there (the pitch is 180). This measures, from the matrix
// ZBrush now has, the roll that turns it onto the slot's view.
// text: "slot rz" (rz: the roll TransformSet was given). Returns the rz to
// set, in [0, 360) (TransformSet divides it unsigned: no negative values),
// or -1 already on the view, -2 camera not read, -3 not looking along the
// slot's axis (a roll cannot fix it), -4 bad arguments.
ZFUNC RSViewRoll(char* text, double, char*, int, char*, int, char**)
{
	int slot;
	double rz;
	if (!text || sscanf(text, "%d %lf", &slot, &rz) != 2 || slot < 0 || slot >= kDefaultView || !std::isfinite(rz))
		return -4;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	double pos[3], sc[3], m[9];
	const bool camera = gNativeOk && zbn::Camera(pos, sc, m);
	const int code = camera ? RotCode(m) : -2;
	double result = -2;
	char line[400];
	if (!camera) {
		sprintf_s(line, "view roll: view %d, camera not read (native %d)", slot, gNativeOk ? 1 : 0);
	} else if (ViewSlotForCode(code) == slot) {
		result = -1;
		sprintf_s(line, "view roll: view %d, already there (code %d)", slot, code);
	} else {
		// The matrix as read (not RotFix'd): ZBrush's roll keeps its third row
		// and turns the other two about it (build 480's log: code 9022 with
		// rz 180 became 9202, rows 0 and 1 negated, row 2 kept; comparing
		// RotFix's third row, the transposed column, sent Right to Left).
		double want[9];
		DecodeViewCode(kViewCodes[slot], want);
		const double* now = m;
		const double* a = now;
		const double* b = want;
		const double* n = want + 6;
		const double axis = now[6] * n[0] + now[7] * n[1] + now[8] * n[2];
		if (axis < 0.999) {
			result = -3;
			sprintf_s(line, "view roll: view %d, code %d looks along %.4f %.4f %.4f, not the view's axis %.0f %.0f %.0f (dot %.4f)",
				slot, code, now[6], now[7], now[8], n[0], n[1], n[2], axis);
		} else {
			const double cx = a[1] * b[2] - a[2] * b[1], cy = a[2] * b[0] - a[0] * b[2], cz = a[0] * b[1] - a[1] * b[0];
			const double turn = atan2(n[0] * cx + n[1] * cy + n[2] * cz, a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) * 180.0 / 3.14159265358979323846;
			double set = fmod(rz + turn, 360.0);
			if (set < 0)
				set += 360.0;
			set = floor(set * 1000.0 + 0.5) / 1000.0;
			if (set >= 360.0)
				set = 0;
			result = set;
			sprintf_s(line, "view roll: view %d, code %d is rolled %.3f degrees from %d: set rz %.3f (was %.3f)",
				slot, code, turn, kViewCodes[slot], set, rz);
		}
	}
	ProjectLog(line, L"");
	LeaveCriticalSection(&gOverlayLock);
	return static_cast<float>(result);
}

// text: "rx ry rz". 1 if every angle is a multiple of 45 degrees (a
// snapped view), else 0.
ZFUNC RSViewSnapped(char* text, double, char*, int, char*, int, char**)
{
	double r[3];
	if (!text || sscanf(text, "%lf %lf %lf", &r[0], &r[1], &r[2]) != 3)
		return 0;
	for (double a : r)
		if (AngleDiff(a, 45 * floor(a / 45 + 0.5)) > 0.5)
			return 0;
	return 1;
}

// text: "slot rx ry rz". The other slot (0-39) already using this rotation,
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
static bool gPrepStandIn = false;  // gPrep is the stand-in camera's (RSViewPrepNoModel)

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
	gPrepStandIn = false;
	return 1;
}

// text: "slot": the view an image is about to be loaded for, with no model in
// Edit (the panel's add button): the stand-in camera's anchor, so the image
// waits for a model (View::provisional). Returns 1, or -1.
ZFUNC RSViewPrepNoModel(char* text, double, char*, int, char*, int, char**)
{
	const int slot = text ? atoi(text) : -1;
	if (!text || slot < 0 || slot >= kDefaultView || !gOverlay.visible)
		return -1;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	gPrepSlot = slot;
	gPrep[0] = kStandInScale;
	gPrep[1] = gOverlay.docW * 0.5;
	gPrep[2] = gOverlay.docH * 0.5;
	gPrep[3] = gPrep[4] = gPrep[5] = 0;
	gPrepStandIn = true;
	LeaveCriticalSection(&gOverlayLock);
	return 1;
}

// Sets a slot's anchor from RSViewPrep's values and shows it; the
// silhouette is recorded as it is now. Call with the lock.
// Images loaded into each view slot this session (AnchorSlot, once a load
// has gone through): Add to Current View from the panel tells a load from a
// cancelled dialog by it. The stored path can't: the image is copied into
// the project as "Front.png" and so on, the same name for a new one.
static int gViewLoads[kViewSlots] = {};

static void AnchorSlot(int slot, const double* v)
{
	View& w = gViews[slot];
	++gViewLoads[slot];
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
static void RequestModeSync();
static std::wstring gCurrentZpr;  // the ZBrush project last opened or saved
static std::atomic<unsigned> gJefHotkeyProjectLoad{0};

static std::string Utf8(const std::wstring& w);
static bool IsFolder(const std::wstring& path);

static std::string ProjectImage(int, const std::wstring& source)
{
	return Utf8(jefstore::StoreImage(source));
}

// Each unlinked sculpt gets a new project, even when it uses the same photo.
static void EnsureReferenceProject(const std::wstring& source)
{
	if (!gProjectDir.empty()) return;
	const std::wstring dir = jefstore::NewProject(gCurrentZpr.empty() ? source : gCurrentZpr);
	if (dir.empty()) return;
	// Resolve legacy paths before changing the project directory.
	std::vector<View> before(gViews, gViews + kViewSlots);
	for (View& v : before)
		if (!v.path.empty() && !v.path.starts_with("@Jef\\"))
			v.path = Utf8(ResolveImage(v.path));
	std::vector<ReferenceSet> refs(gReferences, gReferences + kDefaultView);
	for (ReferenceSet& set : refs)
		for (View& v : set.entries)
			if (!v.path.empty() && !v.path.starts_with("@Jef\\"))
				v.path = Utf8(ResolveImage(v.path));
	SwitchProject(dir);
	if (std::any_of(gViews, gViews + kViewSlots, [](const View& v) { return v.used; }))
		return;
	std::move(before.begin(), before.end(), gViews);
	std::move(refs.begin(), refs.end(), gReferences);
	for (int slot = 0; slot < kDefaultView; ++slot) {
		for (int index = 0; index < ReferenceCount(slot); ++index) {
			View& v = ReferenceAt(slot, index);
			const std::string stored = ProjectImage(slot, Widen(v.path.c_str()));
			if (!stored.empty()) v.path = stored;
			SaveReferenceMask(v, slot, gReferences[slot].maskIds[index]);
		}
	}
	SaveMask(kDefaultView);
	SaveViews();
}

// Starts a new render and tracking state for the open project. Caller holds
// the tracking and overlay locks.
static void ResetProjectReferencePresentation()
{
	gAutoFitCapturing = false;
	gFitPointArmed = false;
	gFitPoint = {};
	gAdjustDrag = 0;
	for (auto& view : gViews) {
		view.undo.clear();
		view.redo.clear();
	}
	for (auto& refs : gReferences)
		for (auto& view : refs.entries) {
			view.undo.clear();
			view.redo.clear();
		}
	++gReferenceProjectRevision;
	gCameraView = -1;
	SetCameraSnapped(false);
	gRotSettled = false;
	gRotChangedAt = GetTickCount();
	gRotMovedSinceSettled = true;
	BlankView();
}

// Makes dir (with a trailing backslash) the project: remembered for next
// time, and its views and settings loaded. Caller holds both locks.
static void SwitchProject(const std::wstring& dir)
{
	const int modeBefore = gMode;
	ResetProjectReferencePresentation();
	gProjectTried = true;
	gProjectDir = jefstore::ImportProject(dir);
	RememberProject(gProjectDir);
	if (FILE* f = OpenLog()) {
		char utf8[MAX_PATH * 3] = {0};
		WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
		fprintf(f, "%lu project %s\n", GetTickCount(), utf8);
		fclose(f);
	}
	for (View& view : gViews)
		view = View();
	for (ReferenceSet& refs : gReferences)
		refs = ReferenceSet();
	std::fill(std::begin(gPanelBlank), std::end(gPanelBlank), false);
	// No project (a ZBrush project without one): no views until an image is
	// loaded, which starts one.
	gViewsLoaded = dir.empty();
	gDisplayLoaded = false;
	LoadViews();
	LoadDisplay();
	// References added without a model take the next model camera.
	if (gOverlay.visible && AnyProvisional())
		gAwaitModel = true;
	// The mode is saved per project. Changing it here changes only the DLL:
	// ZBrush's mode switches and Auto Persp follow only the mode buttons'
	// scripts, so run the new mode's button (build 489 left PureRef lit and
	// Persp on after a project without references set Classic). PureRef has
	// nothing to show without an image (its switch greys out): Classic.
	if (gMode != modeBefore || (gMode == 1 && !AnyViewHasImage()))
		RequestModeSync();
}

// ---------------------------------------------------------------------------
// Only real opens, saves and QuickSaves count. The registry associates
// paths and complete file digests with the reference project and board.
// Older sibling link files are read only on migration.
#include "JefRegistry.h"
static uint64_t gZprOpenRevision = 0;
static CRITICAL_SECTION gZprLock;
static bool gZprReady = false;
// How ZBrush's project files are watched (the Compatibility Check): 0 not,
// 1 ntdll, 2 the modules' imports, 3 by another Jef DLL in ZBrush.
static int gZprWatch = 0;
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
	if (FILE* f = OpenLog()) {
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
	const DWORD attr = GetFileAttributesW(jefstore::ReadPath(path).c_str());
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
	for (int i : {1, 2}) {
		if (!lines[i][0]) continue;
		const std::wstring dir = jefstore::Dir((i == 1 ? FolderOf(link) : L"") + Widen(lines[i]));
		if (IsFolder(dir)) return dir;
		const std::wstring imported = jefstore::ImportedProjectPath(dir);
		if (jefstore::File(imported + L"project.jef")) return imported;
	}
	return L"";
}

// The board's file a link names (relative to the link first, then
// absolute), if it is there. Empty if none.
static std::wstring ReadLinkBoard(const std::wstring& link)
{
	FILE* f = _wfopen(link.c_str(), L"rb");
	if (!f)
		return L"";
	char lines[6][1024] = {{0}};
	for (int i = 0; i < 6 && fgets(lines[i], sizeof(lines[i]), f); ++i)
		lines[i][strcspn(lines[i], "\r\n")] = 0;
	fclose(f);
	if (strcmp(lines[0], "Jef link") != 0 || strcmp(lines[3], "board") != 0)
		return L"";
	auto file = [](const std::wstring& p) {
		const DWORD a = p.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(p.c_str());
		return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
	};
	const std::wstring rel = lines[4][0] ? FolderOf(link) + Widen(lines[4]) : L"";
	const std::wstring abs = Widen(lines[5]);
	for (const std::wstring& candidate : {rel, abs}) {
		if (candidate.empty()) continue;
		if (file(candidate)) return std::filesystem::path(candidate).lexically_normal().native();
		const std::wstring managed = jefstore::BoardFor(candidate, false);
		if (file(managed)) return managed;
	}
	return L"";
}

// ZBrush loaded (read in full) or saved a project.
// A ZBrush project opened while the board had changes not saved: its board
// (empty: a new, empty one) waits until the user says what to do, asked
// just after ZBrush has finished opening the project (BoardAskSoon).
static const UINT WM_RS_BOARDASK = WM_APP + 44;
static bool gBoardAskPending = false;
static std::wstring gBoardAskFile;
static void BoardAskSoon();

// One of ZBrush's QuickSaves, written while another project stays open. Any
// ZBrush: a .zpr in a folder named QuickSave (ZBrush keeps them in
// <ZBrushQuickSavePath.txt's folder>\QuickSave), or named as one (2023:
// "ZPUBLIC_QuickSave/QS_" and "Recovered_" then a number, as sub_140A606E0
// names them; 2027 names them "ZQUICKSAVE_...").
static bool IsQuickSave(const std::wstring& zpr)
{
	const std::wstring folder = FolderOf(zpr);
	std::wstring name = zpr.substr(folder.size());
	const size_t slash = folder.find_last_of(L"\\/", folder.size() >= 2 ? folder.size() - 2 : 0);
	std::wstring last = folder.substr(slash == std::wstring::npos ? 0 : slash + 1);
	if (!last.empty() && (last.back() == L'\\' || last.back() == L'/'))
		last.pop_back();
	std::wstring upper = name;
	CharUpperBuffW(&upper[0], static_cast<DWORD>(upper.size()));
	return _wcsicmp(last.c_str(), L"QuickSave") == 0 || _wcsnicmp(name.c_str(), L"QS_", 3) == 0 || _wcsnicmp(name.c_str(), L"Recovered_", 10) == 0 ||
		upper.find(L"QUICKSAVE") != std::wstring::npos;
}

// The board as it is now, saved with ZBrush project zpr as its own
// "<project>.jefboard", tracked by the registry (none if the board is
// empty). Returns the file ("" for none).
static std::wstring SaveBoardWith(const std::wstring& zpr)
{
	std::wstring file;
	if (!gBoard.empty()) {
		file = jefstore::BoardFor(zpr, true, jefindex::Stamp(zpr));
		if (SaveBoardTo(file))
			ProjectLog("board saved with the zbrush project as", file);
		else {
			ProjectLog("board save failed, keeping the previous link:", file);
			return L"";
		}
	}
	if (!jefindex::Register(zpr, gProjectDir, file)) ProjectLog("registry: could not record save:", zpr);
	return file;
}

// A ZBrush project opened with the overlay on: what is baked into its canvas
// layer (ZBrush's own Image Plane, a fill) is cleared, as pressing Overlay
// does ([IPress, "Layer:Clear"]), once ZBrush has finished opening it: a
// timer on ZBrush's UI thread (where it reads its files), run by its message
// loop.
static bool SafePressItem(const char* path)
{
	__try {
		return zbn::PressItem(path);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

// ZBrush's open menus closed, as a click off them closes them in ZBrush (a
// click on the board's window never reaches ZBrush). ZBrush's UI thread.
static bool SafeClosePopups()
{
	__try {
		return zbn::ClosePopups();
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static void CanvasClearSoon()
{
	const DWORD ui = gZBrushWnd ? GetWindowThreadProcessId(gZBrushWnd, nullptr) : 0;
	if (!ui || ui != GetCurrentThreadId()) {
		ProjectLog("project opened off ZBrush's UI thread: its canvas layer is not cleared", L"");
		return;
	}
	static UINT_PTR timer = 0;
	if (timer)
		return;
	timer = SetTimer(nullptr, 0, 500, [](HWND, UINT, UINT_PTR id, DWORD) {
		KillTimer(nullptr, id);
		timer = 0;
		if (!gOverlay.visible || !gNativeOk)
			return;
		const bool pressed = SafePressItem("Layer:Clear");
		ProjectLog(pressed ? "project opened with the overlay on: its canvas layer cleared (Layer:Clear)" :
			"project opened with the overlay on: Layer:Clear not found, canvas layer left", L"");
	});
}

// Called with both locks, in tracking then overlay order. Never let a slow
// hash of a previous sculpt replace the current board or newly loaded photos.
static void OpenAssociatedBoard(const std::wstring& board)
{
	LoadBoard();
	if (board.empty() && BoardFile().empty() && gBoard.empty()) return;
	if (gBoardChanged && !gBoard.empty()) {
		gBoardAskPending = true;
		gBoardAskFile = board;
		if (!gTesting) BoardAskSoon();
	} else {
		gBoardAskPending = false;
		BoardOpen(board);
	}
	if (!gTesting) BoardRedraw();
}

static void ApplyProjectMatches()
{
	jefindex::Job job;
	while (jefindex::Next(job)) {
		const auto& r = job.record;
		EnsureLock();
		EnterCriticalSection(&gTrackLock);
		EnterCriticalSection(&gOverlayLock);
		if (job.open == gZprOpenRevision && r.path == gCurrentZpr && job.refs == gReferenceProjectRevision &&
			job.board == gBoardRevision && r.stamp == jefindex::Stamp(r.path)) {
			auto match = r;
			// Give a recovered copy its own editable board snapshot. The
			// references and shared images retain their existing identities.
			if (!r.board.empty() && jefstore::File(r.board)) {
				const auto file = jefstore::BoardFor(r.path, true, r.stamp);
				if (_wcsicmp(file.c_str(), r.board.c_str()) && jefstore::CopyManaged(r.board, file))
					match.board = file;
			}
			if (!match.project.empty() && IsFolder(match.project)) SwitchProject(match.project);
			if (!match.board.empty() && jefstore::File(match.board)) OpenAssociatedBoard(match.board);
			jefindex::Write(jefindex::ByPath(match.path), match);
			ProjectLog("registry: restored by SHA-256:", r.path);
			gRedrawPending = true;
		}
		LeaveCriticalSection(&gOverlayLock);
		LeaveCriticalSection(&gTrackLock);
		if (gOverlayWnd) PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	}
}

static void ZprDone(const std::wstring& zpr, bool write)
{
	if (jefstore::internalRead) return;
	EnsureLock();
	if (!write) EnterCriticalSection(&gTrackLock);
	EnterCriticalSection(&gOverlayLock);
	const bool quick = write && IsQuickSave(zpr);
	const bool changedFile = _wcsicmp(zpr.c_str(), gCurrentZpr.c_str()) != 0;
	if (!quick) {
		gCurrentZpr = zpr;
		++gZprOpenRevision;
	}
	if (write) {
		// An observed incremental save inherits references even when the
		// sculpt bytes changed. Each .zpr keeps its own board snapshot.
		LoadBoard();
		std::wstring file = SaveBoardWith(zpr);
		if (quick && !gCurrentZpr.empty())
			file = SaveBoardWith(gCurrentZpr);
		if (!file.empty() || gBoard.empty()) {
			BoardFileIs(file);
			gBoardChanged = false;
			SaveBoard(false);
		}
	} else {
		++gJefHotkeyProjectLoad;
		gBoardAskPending = false;
		const auto stamp = jefindex::Stamp(zpr);
		jefindex::Record record;
		const bool known = jefindex::Known(zpr, stamp, record);
		std::wstring dir, board;
		if (known) {
			dir = record.project;
			board = record.board;
			if (record.hash.empty()) jefindex::Enqueue({record});
		} else if (!jefstore::File(jefindex::ByPath(zpr))) {
			// A pre-registry project can be adopted on its original PC.
			// Once registered, a stale sidecar must never override new data.
			dir = ReadLink(LinkFor(zpr));
			if (dir.empty()) dir = ReadLink(zpr.substr(0, zpr.size() - 4) + L".jref");
			board = ReadLinkBoard(LinkFor(zpr));
		}
		dir = jefstore::ImportProject(dir);
		if (!dir.empty() && !IsFolder(dir)) dir.clear();
		if (!board.empty() && !jefstore::File(board)) board.clear();
		const bool lookup = !known && dir.empty() && board.empty();
		LoadBoard();
		// Defer any unsaved-board question until we know what was found.
		if (!(lookup && gBoardChanged && !gBoard.empty())) OpenAssociatedBoard(board);
		if (dir.empty() || !gProjectTried || _wcsicmp(dir.c_str(), gProjectDir.c_str()) != 0)
			SwitchProject(dir);
		else if (changedFile)
			ResetProjectReferencePresentation();
		if (lookup) {
			if (!stamp.empty()) jefindex::Enqueue({{zpr, stamp}, gZprOpenRevision, gReferenceProjectRevision.load(), gBoardRevision});
		} else if (!known) {
			if (!board.empty() && !jefstore::Under(board, jefstore::Boards())) {
				const auto managed = jefstore::BoardFor(board, false);
				if (jefstore::File(managed)) board = managed;
			}
			jefindex::Register(zpr, dir, board);
		}
		if (gOverlay.visible && !gTesting) CanvasClearSoon();
	}
	LeaveCriticalSection(&gOverlayLock);
	if (!write) LeaveCriticalSection(&gTrackLock);
	if (gOverlayWnd) PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
}

static void TrackZprAs(HANDLE h, const std::wstring& path, bool write)
{
	if (jefstore::internalRead || h == INVALID_HANDLE_VALUE || !h || !IsZpr(path))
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
	// Each stub's first bytes, put back if a later one can't be hooked (the
	// imports are watched then, and both at once would see every file twice).
	BYTE saved[6][8];
	for (int i = 0; i < 6; ++i)
		memcpy(saved[i], GetProcAddress(ntdll, names[i]), 8);
	// NtClose last: the others must be in place before closes are watched.
	const void* hooks[6] = {reinterpret_cast<const void*>(&HookNtCreateFile), reinterpret_cast<const void*>(&HookNtOpenFile),
		reinterpret_cast<const void*>(&HookNtReadFile), reinterpret_cast<const void*>(&HookNtCreateSection),
		reinterpret_cast<const void*>(&HookNtSetInformationFile), reinterpret_cast<const void*>(&HookNtClose)};
	void** reals[6] = {reinterpret_cast<void**>(&gNtCreateFile), reinterpret_cast<void**>(&gNtOpenFile), reinterpret_cast<void**>(&gNtReadFile),
		reinterpret_cast<void**>(&gNtCreateSection), reinterpret_cast<void**>(&gNtSetInformationFile), reinterpret_cast<void**>(&gNtClose)};
	int done = 0;
	while (done < 6 && HookStub(ntdll, names[done], hooks[done], reals[done], page))
		++done;
	if (done == 6)
		return true;
	// A thread already in a hook's copy jumps back to the stub's own bytes,
	// so putting them back is safe.
	for (int i = 0; i < done; ++i) {
		BYTE* fn = reinterpret_cast<BYTE*>(GetProcAddress(ntdll, names[i]));
		DWORD old;
		if (VirtualProtect(fn, 8, PAGE_EXECUTE_READWRITE, &old)) {
			memcpy(fn, saved[i], 8);
			VirtualProtect(fn, 8, old, &old);
			FlushInstructionCache(GetCurrentProcess(), fn, 8);
		}
	}
	ProjectLog("ntdll hook not placed, watching imports instead:", Widen(names[done]));
	return false;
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
		gZprWatch = 3;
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
		gZprWatch = 1;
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
	gZprWatch = patched ? 2 : 0;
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
	EnterCriticalSection(&gTrackLock);
	EnterCriticalSection(&gOverlayLock);
	SwitchProject(path);
	if (!gCurrentZpr.empty())
		jefindex::Register(gCurrentZpr, gProjectDir, L"", true);
	LeaveCriticalSection(&gOverlayLock);
	LeaveCriticalSection(&gTrackLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	return 1;
}

// text: "name" returns a stored number (0 if none), "name value" stores it.
// Kept in the shared values.txt (the saved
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
	const std::wstring path = jefstore::Settings() + L"values.txt";
	if (FILE* f = jefstore::OpenRead(path)) {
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
		jefstore::WriteFileSafe(path, [&](FILE* f) {
			for (const auto& kv : values)
				fprintf(f, "%s %.6f\n", kv.first.c_str(), kv.second);
		});
		return static_cast<float>(value);
	}
	return static_cast<float>(found);
}

// All entry points share selection, so the active reference is the one
// Classic shows on the next snap to this view.
static void SetReference(int slot, int index)
{
	ReferenceSet& refs = gReferences[slot];
	if (index == refs.active)
		return;
	refs.entries[refs.active] = std::move(gViews[slot]);
	gViews[slot] = std::move(refs.entries[index]);
	refs.active = index;
}

static void RefreshReference(int slot)
{
	if (gActiveView == slot) {
		if (!gViews[slot].used)
			BlankView();
		else if (gViewAway)
			ShowViewAway(slot);
		else
			ActivateView(slot);
	}
	gRedrawPending = true;
}

static void RedrawReferences()
{
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
}

// Called by ZScript between fits on its UI thread, after the Load References
// dialog closes so that ZBrush can draw and settle the model.
ZFUNC RSFitAll(char* text, double, char*, int, char*, int, char**)
{
	char action[12] = {};
	int successes = 0;
	if (!text || sscanf(text, "%11s %d", action, &successes) < 1)
		return -1;
	EnsureLock();
	EnterCriticalSection(&gTrackLock);
	EnterCriticalSection(&gOverlayLock);
	int result = -1;
	bool done = false;
	if (strcmp(action, "begin") == 0 && gOverlay.visible && gFitBatch.mode < 0 && gPanelFitSlot < 0) {
		LoadViews();
		for (int slot : kPureRefViewOrder)
			for (int index = 0; index < ReferenceCount(slot); ++index)
				gFitBatch.targets.emplace_back(slot, index);
		result = static_cast<int>(gFitBatch.targets.size());
		if (result) {
			gFitBatch.mode = gMode;
			gFitBatch.previousView = gActiveView;
			gFitBatch.lastSnapped = gLastSnapped;
			std::copy(std::begin(gPerspFor), std::end(gPerspFor), gFitBatch.persp);
			for (int slot = 0; slot < kDefaultView; ++slot)
				gFitBatch.originalSelection[slot] = gReferences[slot].active;
			gMode = 0;
			gRedrawPending = true;
		}
	} else if (strcmp(action, "next") == 0 && gFitBatch.mode >= 0 && gFitBatch.next < gFitBatch.targets.size()) {
		const auto [slot, index] = gFitBatch.targets[gFitBatch.next++];
		gPanelFitSlot = slot;
		SetReference(slot, index);
		RefreshReference(slot);
		result = slot;
	} else if (strcmp(action, "finish") == 0 && gFitBatch.mode >= 0) {
		for (int slot = 0; slot < kDefaultView; ++slot)
			if (ReferenceCount(slot))
				SetReference(slot, gFitBatch.originalSelection[slot]);
		gMode = gFitBatch.mode;
		const std::vector<int> codes = CurrentRotCodes();
		SetCameraSnapped(SnappedViewSlot(codes) >= 0);
		if (codes.empty() && ViewHasImage(gFitBatch.previousView)) {
			gCameraView = -1;
			ShowViewAway(gFitBatch.previousView);
		} else {
			gViewAway = true;
			ViewTickCodes(codes);
		}
		gLastSnapped = gFitBatch.lastSnapped;
		std::copy(std::begin(gFitBatch.persp), std::end(gFitBatch.persp), gPerspFor);
		const int total = static_cast<int>(gFitBatch.targets.size());
		result = std::clamp(successes, 0, static_cast<int>(gFitBatch.next));
		gFitSummary = L"Auto Fit All: " + std::to_wstring(result) + L"/" + std::to_wstring(total) + L" successful";
		gPanelFitSlot = -1;
		gFitBatch = {};
		SaveDisplay();
		gShownSet = false;
		gRedrawPending = true;
		done = true;
	}
	LeaveCriticalSection(&gOverlayLock);
	LeaveCriticalSection(&gTrackLock);
	if (done) {
		gLoadImagesDeferred = false;
		RedrawReferences();
		ReopenLoadImages();
	}
	return static_cast<float>(result);
}

static void SelectReference(int slot, int index, int step = 0)
{
	EnsureLock();
	// The tracking worker reads the current View and mask under gTrackLock.
	// Match its lock order before replacing either of them.
	EnterCriticalSection(&gTrackLock);
	EnterCriticalSection(&gOverlayLock);
	LoadViews();
	const int count = ReferenceCount(slot);
	if (count && step)
		index = (gReferences[slot].active + count + step) % count;
	const bool valid = count && index >= 0 && index < count;
	const bool leavingBlank = valid && gPanelBlank[slot];
	if (leavingBlank) {
		gPanelBlank[slot] = false;
		gRedrawPending = true;
	}
	const bool changed = valid && index != gReferences[slot].active;
	if (changed) {
		SetReference(slot, index);
		SaveViews();
		RefreshReference(slot);
	}
	LeaveCriticalSection(&gOverlayLock);
	LeaveCriticalSection(&gTrackLock);
	if (changed || leavingBlank)
		RedrawReferences();
}

static int PanelReferenceAfter(int active, int count, bool blank, int step)
{
	const int choices = count + (count < kReferencesPerView);
	return ((blank ? count : active) + choices + step) % choices;
}

static void StepPanelReference(int slot, int step)
{
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	const int count = ReferenceCount(slot);
	if (!count) {
		LeaveCriticalSection(&gOverlayLock);
		return;
	}
	const int next = PanelReferenceAfter(gReferences[slot].active, count, gPanelBlank[slot], step);
	if (next == count) {
		gPanelBlank[slot] = true;
		gRedrawPending = true;
	}
	LeaveCriticalSection(&gOverlayLock);
	if (next == count)
		RedrawReferences();
	else
		SelectReference(slot, next);
}

static int RemoveReference(int slot)
{
	EnsureLock();
	EnterCriticalSection(&gTrackLock);
	EnterCriticalSection(&gOverlayLock);
	LoadViews();
	const int count = ReferenceCount(slot);
	if (count) {
		ReferenceSet& refs = gReferences[slot];
		const int removed = refs.active;
		jefstore::Erase(auto_fit_subject::Path(slot, refs.maskIds[removed]));
		if (count > 1)
			SetReference(slot, removed == count - 1 ? removed - 1 : removed + 1);
		else
			gViews[slot] = View();
		refs.entries.erase(refs.entries.begin() + removed);
		refs.maskIds.erase(refs.maskIds.begin() + removed);
		refs.active = std::min(removed, std::max(0, count - 2));
		if (count == 1)
			gPanelBlank[slot] = false;
		SaveViews();
		RefreshReference(slot);
	}
	LeaveCriticalSection(&gOverlayLock);
	LeaveCriticalSection(&gTrackLock);
	if (count)
		RedrawReferences();
	return count ? count - 1 : 0;
}

static std::vector<std::wstring> PickReferenceImages(HWND owner)
{
	std::vector<wchar_t> buffer(64 * 1024, 0);
	OPENFILENAMEW dialog = {sizeof dialog};
	dialog.hwndOwner = owner;
	dialog.lpstrFilter = L"Images (*.jpg;*.jpeg;*.png;*.webp;*.bmp;*.tif;*.tiff;*.gif;*.psd)\0*.jpg;*.jpeg;*.png;*.webp;*.bmp;*.tif;*.tiff;*.gif;*.psd\0All files\0*.*\0";
	dialog.lpstrFile = buffer.data();
	dialog.nMaxFile = static_cast<DWORD>(buffer.size());
	dialog.lpstrTitle = L"Jef: Add Reference Images";
	dialog.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	char opening[] = "1", closed[] = "0";
	RSFileDialog(opening, 0, nullptr, 0, nullptr, 0, nullptr);
	const bool picked = GetOpenFileNameW(&dialog) != FALSE;
	RSFileDialog(closed, 0, nullptr, 0, nullptr, 0, nullptr);
	if (!picked)
		return {};
	std::vector<std::wstring> files;
	const std::wstring first = buffer.data();
	const wchar_t* name = buffer.data() + first.size() + 1;
	if (!*name)
		files.push_back(first);
	for (; *name; name += wcslen(name) + 1)
		files.push_back(first + L"\\" + name);
	return files;
}

// A new reference is shown immediately only when the model is snapped to
// that exact slot. If it replaces the selection of the last view while the
// camera is away, clear that old display until the next matching snap.
static void PresentAddedReference(int slot, bool here)
{
	if (here)
		ActivateView(slot);
	else if (gViews[slot].provisional)
		ShowViewAway(slot);
	else if (gActiveView == slot)
		BlankView();
}

// standIn: Load References opened with no model in Edit (anchor is the stand-in
// camera's): the references wait for a model (View::provisional).
static int AddReferenceImages(int slot, const double* anchor, const std::vector<std::wstring>& files, bool standIn = false)
{
	if (slot < 0 || slot >= kDefaultView || anchor[0] <= 0 || files.empty())
		return 0;
	int added = 0;
	EnsureLock();
	for (const std::wstring& source : files) {
		if (added == kReferencesPerView)
			break;
		std::vector<uint32_t> pixels;
		if (!OpenBitmap(source, pixels))
			continue;
		// Network I/O and hashing precede the render locks.
		const auto stored = ProjectImage(slot, source);
		if (stored.empty()) { ProjectLog("references: could not store the image:", source); continue; }
		EnterCriticalSection(&gTrackLock);
		EnterCriticalSection(&gOverlayLock);
		LoadViews();
		EnsureReferenceProject(source);
		if (gProjectDir.empty()) {
			LeaveCriticalSection(&gOverlayLock);
			LeaveCriticalSection(&gTrackLock);
			break;
		}
		ReferenceSet& refs = gReferences[slot];
		if (ReferenceCount(slot) == kReferencesPerView) {
			LeaveCriticalSection(&gOverlayLock);
			LeaveCriticalSection(&gTrackLock);
			break;
		}
		int id = 0;
		while (std::find(refs.maskIds.begin(), refs.maskIds.end(), id) != refs.maskIds.end())
			++id;
		const std::vector<int> codes = CurrentRotCodes();
		View reference;
		reference.used = true;
		reference.path = stored;
		reference.scale = anchor[0];
		reference.ax = anchor[1];
		reference.ay = anchor[2];
		if (standIn) {
			// A model may have come into Edit since the dialog opened: then
			// its camera, as an add with a model takes.
			double pos[3], sc[3], m[9];
			if (!gAwaitModel && zbn::Camera(pos, sc, m) && sc[0] > 0) {
				reference.scale = sc[0];
				reference.ax = pos[0];
				reference.ay = pos[1];
			} else {
				reference.provisional = true;
				reference.scale = kStandInScale;
				reference.ax = gOverlay.docW * 0.5;
				reference.ay = gOverlay.docH * 0.5;
				if (gOverlay.visible)
					gAwaitModel = true;
			}
		}
		// A legacy reference may still be displayed at a different pole roll,
		// but a newly assigned image belongs to its actual selected snap.
		const bool here = !reference.provisional && SnappedViewSlot(codes) == slot;
		if (here) {
			reference.rx = anchor[3];
			reference.ry = anchor[4];
			reference.rz = anchor[5];
			reference.codes = codes;
		}
		const int index = ReferenceCount(slot);
		refs.entries.push_back(std::move(reference));
		refs.maskIds.push_back(id);
		// An ID can be reused after removal. Its old mask belongs to the old image.
		jefstore::Erase(MaskPath(slot, id));
		jefstore::Erase(auto_fit_subject::Path(slot, id));
		if (!index)
			gViews[slot] = std::move(refs.entries[0]);
		if (!added) {
			gPanelBlank[slot] = false;
			SetReference(slot, index);
			PresentAddedReference(slot, here);
		}
		++gViewLoads[slot];
		++added;
		SaveViews();
		gRedrawPending = true;
		const bool full = ReferenceCount(slot) == kReferencesPerView;
		LeaveCriticalSection(&gOverlayLock);
		LeaveCriticalSection(&gTrackLock);
		if (full)
			break;
	}
	if (added) {
		EnterCriticalSection(&gOverlayLock);
		if (!gCurrentZpr.empty())
			jefindex::Register(gCurrentZpr, gProjectDir, L"", true);
		LeaveCriticalSection(&gOverlayLock);
		RedrawReferences();
	}
	return added;
}

// RSViewPrep supplies the target view and camera anchor for Add to Current View.
// "pick" opens the multi-file dialog. A path loads that file directly.
ZFUNC RSViewImage(char* text, double, char*, int, char*, int, char**)
{
	const int slot = gPrepSlot;
	gPrepSlot = -1;
	if (slot < 0)
		return -2;
	double anchor[6];
	memcpy(anchor, gPrep, sizeof anchor);
	const bool standIn = gPrepStandIn;
	gPrepStandIn = false;
	const bool picker = !text || !*text || strcmp(text, "pick") == 0;
	const std::vector<std::wstring> files = picker ? PickReferenceImages(gZBrushWnd) : std::vector<std::wstring>{Widen(text)};
	if (files.empty())
		return 0;
	const int added = AddReferenceImages(slot, anchor, files, standIn);
	if (added < static_cast<int>(files.size())) {
		char notice[] = "~Jef: Some images were skipped. Each view holds six readable images.";
		RSStatus(notice, 0, nullptr, 0, nullptr, 0, nullptr);
	}
	return added || picker ? static_cast<float>(added) : -1;
}

// text: what just happened. The reference's placement is logged 0.4 s
// later, once the blits show it (Auto Fit after it put the view back); with
// "now " first, at once (Auto Fit before it frames).
ZFUNC RSLogPlacement(char* text, double, char*, int, char*, int, char**)
{
	if (text && !strncmp(text, "now ", 4)) {
		LogPlacement(text + 4);
		return 1;
	}
	static char why[64];
	strncpy_s(why, text ? text : "asked", _TRUNCATE);
	RequestPlacementLog(why, 400);
	return 1;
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

// text: "slot". Removes the active reference for that view.
ZFUNC RSViewClear(char* text, double, char*, int, char*, int, char**)
{
	const int slot = text ? atoi(text) : -1;
	if (slot < 0 || slot >= kDefaultView)
		return -1;
	RemoveReference(slot);
	return 1;
}

ZFUNC RSViewUsed(char* text, double, char*, int, char*, int, char**)
{
	LoadViews();
	if (text && strcmp(text, "any") == 0)
		return AnyViewImage() ? 1 : 0;
	const int slot = text ? atoi(text) : -1;
	if (slot < 0 || slot >= kViewSlots)
		return 0;
	return gViews[slot].used ? 1 : 0;
}

// text: "slot axis" (0-2 for rx, ry, rz). -999 if the reference has no
// recorded camera pose on its own snap. The script verifies the reached view.
ZFUNC RSViewSavedAngle(char* text, double, char*, int, char*, int, char**)
{
	int slot, axis;
	if (!text || sscanf(text, "%d %d", &slot, &axis) != 2 || slot < 0 || slot >= kDefaultView || axis < 0 || axis > 2)
		return -999;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	LoadViews();
	const View& view = gViews[slot];
	const double angles[] = {view.rx, view.ry, view.rz};
	const bool saved = view.used && !view.provisional &&
		std::all_of(std::begin(angles), std::end(angles), [](double angle) { return std::isfinite(angle); }) &&
		std::any_of(view.codes.begin(), view.codes.end(), [slot](int code) { return ReferenceSlotForCodes({code}) == slot; });
	const float result = saved ? static_cast<float>(angles[axis]) : -999.0f;
	LeaveCriticalSection(&gOverlayLock);
	return result;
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
static bool gStatusIsAdjustHint = false;
static std::atomic<HWND> gStatusWnd{nullptr};
static const UINT WM_RS_STATUS = WM_APP + 41;

static void PlaceStatus(HWND wnd)
{
	AcquireSRWLockShared(&gStatusLock);
	const std::wstring text = gStatusText;
	const bool adjustHint = gStatusIsAdjustHint;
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
	RECT zr = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
	if (!zb || !GetWindowRect(zb, &zr))
		SystemParametersInfoW(SPI_GETWORKAREA, 0, &zr, 0);
	if (adjustHint) {
		MONITORINFO monitor = {sizeof monitor};
		if (GetMonitorInfoW(MonitorFromWindow(zb ? zb : wnd, MONITOR_DEFAULTTONEAREST), &monitor))
			zr = monitor.rcWork;
	}
	const int x = (zr.left + zr.right - w) / 2;
	const int y = adjustHint ? std::max(zr.top, zr.bottom - h - 24) : zr.top + (zr.bottom - zr.top) / 5;
	SetWindowPos(wnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
	InvalidateRect(wnd, nullptr, TRUE);
}

static LRESULT CALLBACK StatusProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
	static ULONGLONG hideAt = 0;
	switch (msg) {
	case WM_RS_STATUS:
		KillTimer(wnd, 1);
		PlaceStatus(wnd);
		hideAt = wp ? GetTickCount64() + wp : 0;
		if (wp)
			SetTimer(wnd, 1, static_cast<UINT>(wp), nullptr);
		return 0;
	case WM_TIMER: {
		if (!hideAt)
			return 0;
		const ULONGLONG now = GetTickCount64();
		if (now < hideAt) {
			SetTimer(wnd, 1, static_cast<UINT>(hideAt - now), nullptr);
			return 0;
		}
		hideAt = 0;
		KillTimer(wnd, 1);
		AcquireSRWLockExclusive(&gStatusLock);
		gStatusText.clear();
		gStatusIsAdjustHint = false;
		ReleaseSRWLockExclusive(&gStatusLock);
		PlaceStatus(wnd);
		return 0;
	}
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

static float ShowStatus(const char* text, double durationMs, bool adjustHint)
{
	std::string t = text ? text : "";
	// Leading ~s: how long it shows (StatusProc).
	int brief = 0;
	while (brief < 3 && brief < static_cast<int>(t.size()) && t[brief] == '~')
		++brief;
	t.erase(0, brief);
	const WPARAM defaults[] = {0, 3500, 7000, 6000};
	const WPARAM timeout = durationMs > 0 && durationMs <= USER_TIMER_MAXIMUM
		? static_cast<WPARAM>(std::max(1.0, durationMs)) : defaults[brief];
	if (FILE* f = timeout && !t.empty() ? OpenLog() : nullptr) {
		fprintf(f, "%lu notice: %s\n", GetTickCount(), t.c_str());
		fclose(f);
	}
	// ZScript passes "\n" as its two characters ([Note] reads them itself):
	// a line break here.
	for (size_t at = t.find("\\n"); at != std::string::npos; at = t.find("\\n", at + 1))
		t.replace(at, 2, "\n");
	AcquireSRWLockExclusive(&gStatusLock);
	if (adjustHint && !gAdjust) {
		ReleaseSRWLockExclusive(&gStatusLock);
		return 1;
	}
	gStatusText = Widen(t.c_str());
	gStatusIsAdjustHint = adjustHint;
	const HWND current = gStatusWnd.load();
	if (current)
		PostMessageW(current, WM_RS_STATUS, t.empty() ? 0 : timeout, 0);
	ReleaseSRWLockExclusive(&gStatusLock);
	if (current || t.empty())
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
	PostMessageW(gStatusWnd, WM_RS_STATUS, timeout, 0);
	return 1;
}

// text: the message to show over ZBrush ("\n" for a new line), or empty to
// hide it. A positive duration sets the timeout in milliseconds. Otherwise
// leading ~s give the standard timeouts. Returns 1 if the box could be made.
ZFUNC RSStatus(char* text, double durationMs, char*, int, char*, int, char**)
{
	return ShowStatus(text, durationMs, false);
}

static void ShowAdjustHint()
{
	ShowStatus("~~Press Esc or Enter to Complete\\nSquare and arrows move, arms scale (the corner one evenly; Shift: each way), "
		"ring turns (Shift: 15 degree steps). Alt-drag pans the canvas. Ctrl+Z undoes.", 0, true);
}

static void ClearAdjustHint()
{
	AcquireSRWLockExclusive(&gStatusLock);
	if (gStatusIsAdjustHint) {
		gStatusText.clear();
		gStatusIsAdjustHint = false;
		if (const HWND window = gStatusWnd.load())
			PostMessageW(window, WM_RS_STATUS, 0, 0);
	}
	ReleaseSRWLockExclusive(&gStatusLock);
}

ZFUNC RSOverlayStop(char*, double, char*, int, char*, int, char**)
{
	SetOverlayWaiting(false);
	gAutoFitCapturing = false;
	gFitPointArmed = false;
	if (gOverlayWnd) {
		EnterCriticalSection(&gOverlayLock);
		gOverlay.visible = false;
		gViewAway = true;
		gViewJob = 0;
		gAdjust = false;
		gAdjustDrag = 0;
		ClearAdjustHint();
		LeaveCriticalSection(&gOverlayLock);
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
	}
	return 1;
}

static void LogTakenHotkeys();
static void JefKeyInstall();

// Lays ZBrush's menu bar out again once a session, after the script has made
// the JEF menu: IPalette puts it in the bar's alphabetical order but ZBrush
// draws it at the end until the bar is next laid out. 1 if done.
static void CompatAutoSoon();

// The menu bar laid out, here in the script: ZBrush redraws its interface
// when the script ends, so JEF shows in its place at once (build 267).
// Builds 350-353 laid it out from a timer after the script, and the bar kept
// showing JEF at the end until something redrew it. Only the bar and its
// routine are looked up for it (ResolveMenuBar, a tenth of a second).
static bool gMenuBarDone = false;
static void MenuBarLayout()
{
	if (gMenuBarDone)
		return;
	zbn::ResolveMenuBar();
	gMenuBarDone = zbn::LayoutMenuBar();
	ProjectLog(gMenuBarDone ? "menu bar laid out" : ("menu bar not laid out (ZBrush " + zbn::S().version + "):" + zbn::S().notes).c_str(), L"");
}

// The part on ZBrush's thread once Resolve has finished: the hotkeys' hook,
// the first-start check.
static void MenuBarAfterResolve()
{
	static bool once = false;
	if (once)
		return;
	once = true;
	CompatAutoSoon();  // a ZBrush not on the pass list, once ever
	JefKeyInstall();   // ZBrush's thread, once
	LogTakenHotkeys();
}

// Resolve (a second or so: it reads through ZBrush's code) runs on a thread
// of its own as ZBrush starts, so ZBrush's window keeps responding; the rest
// follows on ZBrush's thread when it is done (a timer there). Builds 344-348
// ran it here, freezing ZBrush 9-12 s at every start.
static std::atomic<int> gResolveState{0};  // 0 not started, 1 running, 2 done
ZFUNC RSMenuBar(char*, double, char*, int, char*, int, char**)
{
	MenuBarLayout();
	int expect = 0;
	if (gResolveState.compare_exchange_strong(expect, 1)) {
		std::thread([] {
			const DWORD t = GetTickCount();
			zbn::Resolve();
			char line[96];
			sprintf_s(line, "native lookups done in the background, %lu ms", GetTickCount() - t);
			ProjectLog(line, L"");
			gResolveState = 2;
		}).detach();
		SetTimer(nullptr, 0, 100, [](HWND, UINT, UINT_PTR id, DWORD) {
			if (gResolveState != 2)
				return;
			KillTimer(nullptr, id);
			MenuBarAfterResolve();
		});
	}
	return gMenuBarDone ? 1.0f : 0.0f;
}

ZFUNC RSIsOn(char* text, double, char*, int, char*, int, char**)
{
	char name[16] = {0};
	int n = -1;
	if (!text || sscanf(text, "%15s %d", name, &n) < 1)
		return 0;
	// The hidden logging setting (LoggingOn), for the script's diagnostics.
	if (strcmp(name, "logging") == 0)
		return LoggingOn() ? 1.0f : 0.0f;
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	LoadDisplay();
	const bool visible = gOverlay.visible;
	bool on = false;
	if (strcmp(name, "overlay") == 0) on = visible || gOverlayWaiting;
	else if (strcmp(name, "overlayoff") == 0) on = !visible && !gOverlayWaiting;
	else if (strcmp(name, "overlayactive") == 0) on = visible;
	else if (strcmp(name, "classic") == 0) on = gMode == 0;
	else if (strcmp(name, "pureref") == 0) on = gMode == 1;
	else if (strcmp(name, "board") == 0) on = gMode == 2;
	else if (strcmp(name, "boardedit") == 0) on = gBoardEdit;
	else if (strcmp(name, "boardwide") == 0) on = gBoardWide;
	else if (strcmp(name, "beforeboard") == 0) on = gModeBeforeBoard == 1;  // Board Mode came from PureRef
	else if (strcmp(name, "left") == 0) on = gPanelLeft != 0;
	else if (strcmp(name, "multi") == 0) on = gMulti != 0;
	else if (strcmp(name, "auto3d") == 0) on = gAuto3D != 0;
	else if (strcmp(name, "symmetry") == 0) on = gSymmetry != 0;
	else if (strcmp(name, "autopersp") == 0) on = gAutoPersp != 0;
	else if (strcmp(name, "perspwanted") == 0) on = gPerspFor[gMode != 0];
	else if (strcmp(name, "adjust") == 0) on = gAdjust;
	else if (strcmp(name, "a") == 0) on = gMultiA == n;
	else if (strcmp(name, "b") == 0) on = gMultiB == n;
	const double docW = gOverlay.docW, docH = gOverlay.docH;
	LeaveCriticalSection(&gOverlayLock);
	// ZBrush's Persp, from its projection record; off
	// if it cannot be read.
	if (strcmp(name, "persp") == 0) {
		bool persp = false;
		double eye = 0;
		on = ProjRead(docW, docH, persp, eye) && persp;
	}
	return on ? 1.0f : 0.0f;
}

// Asks for images (any number) and puts them on the board, round the middle
// of the area showing it (aw x ah pixels); returns how many were added.
// Board's dialogs belong to ZBrush's window, and give it the keyboard back
// when they close: Windows would otherwise leave it with the board's window
// (or none), and ZBrush's hotkeys (K, J ...) would not work until ZBrush was
// clicked.
struct BoardKeysBack {
	~BoardKeysBack()
	{
		if (gZBrushWnd && IsWindow(gZBrushWnd)) {
			SetForegroundWindow(gZBrushWnd);
			SetActiveWindow(gZBrushWnd);
			SetFocus(gZBrushWnd);
		}
	}
};

static int BoardAddDialog(HWND owner, int aw, int ah)
{
	BoardKeysBack keys;
	if (aw < 50 || ah < 50)
		aw = ah = 600;
	std::vector<wchar_t> buf(64 * 1024, 0);
	OPENFILENAMEW of = {sizeof of};
	of.hwndOwner = owner;
	of.lpstrFilter = L"Images (*.jpg;*.jpeg;*.png;*.bmp;*.tif;*.tiff;*.gif;*.webp)\0*.jpg;*.jpeg;*.png;*.bmp;*.tif;*.tiff;*.gif;*.webp\0All files\0*.*\0";
	of.lpstrFile = buf.data();
	of.nMaxFile = static_cast<DWORD>(buf.size());
	of.lpstrTitle = L"Jef: Add Images to the Board";
	of.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	char line[256];
	sprintf_s(line, "board add: dialog for an area %d x %d, owner %p", aw, ah, static_cast<void*>(owner));
	ProjectLog(line, L"");
	if (!GetOpenFileNameW(&of)) {
		sprintf_s(line, "board add: no files chosen (dialog error %lu)", CommDlgExtendedError());
		ProjectLog(line, L"");
		return 0;
	}
	// One file: its path. Several: the folder, then each name.
	std::vector<std::wstring> files;
	const std::wstring first = buf.data();
	const wchar_t* p = buf.data() + first.size() + 1;
	if (!*p)
		files.push_back(first);
	for (; *p; p += wcslen(p) + 1)
		files.push_back(first + L"\\" + p);
	sprintf_s(line, "board add: %zu files chosen, first entry:", files.size());
	ProjectLog(line, first);
	StartGdiplus();
	EnterCriticalSection(&gOverlayLock);
	LoadBoard();
	LeaveCriticalSection(&gOverlayLock);
	const int pw = aw, ph = ah;
	int added = 0;
	for (const std::wstring& f : files) {
		// Its size: GDI+, else Windows' own codecs (WebP and the like).
		const DWORD attrs = GetFileAttributesW(f.c_str());
		int w = 0, h = 0, status = -1;
		{
			Gdiplus::Image img(f.c_str());
			status = static_cast<int>(img.GetLastStatus());
			if (status == Gdiplus::Ok) {
				w = static_cast<int>(img.GetWidth());
				h = static_cast<int>(img.GetHeight());
			}
		}
		bool wic = false;
		if (w <= 0 || h <= 0)
			wic = WicImage(f, w, h, nullptr);
		sprintf_s(line, "board add: file %s, GDI+ status %d (token %s), WIC %s, size %d x %d:", attrs == INVALID_FILE_ATTRIBUTES ? "not found" : "found", status,
			gGdiplusToken ? "set" : "none", wic ? "read it" : "not used or failed", w, h);
		ProjectLog(line, f);
		if (w <= 0 || h <= 0)
			continue;
		BoardItem b;
		b.path = Utf8(jefstore::StoreImage(f));
		if (b.path.empty()) { ProjectLog("board: could not store the image:", f); continue; }
		b.w = w;
		b.h = h;
		// On screen half the area's width or height, a step down and across
		// from the one before, round the middle of the area as it shows now
		// (at the board's zoom: board pixels are screen pixels over it).
		EnterCriticalSection(&gOverlayLock);
		const double z = gBoardZoom;
		b.s = std::min(pw * 0.5 / w, ph * 0.5 / h) / z;
		const double step = 30.0 * (added % 8);
		b.x = (pw * 0.5 - w * b.s * z * 0.5 - gBoardPanX + step) / z;
		b.y = (ph * 0.5 - h * b.s * z * 0.5 - gBoardPanY + step) / z;
		gBoard.push_back(b);
		gBoardCount = static_cast<LONG>(gBoard.size());
		LeaveCriticalSection(&gOverlayLock);
		++added;
	}
	EnterCriticalSection(&gOverlayLock);
	SaveBoard();
	BoardRedraw();
	LeaveCriticalSection(&gOverlayLock);
	ProjectLog((std::string("board: ") + std::to_string(added) + " images added").c_str(), L"");
	return added;
}

// A name for Save Board that no file has: the board's file with the next
// free number ("Board_02", "Board_03" ...), in its folder. Empty if none.
static std::wstring BoardNextName()
{
	const std::wstring& file = BoardFile();
	if (file.empty())
		return L"";
	const std::wstring cur = jefstore::Boards() + PathFindFileNameW(file.c_str());
	const size_t slash = cur.find_last_of(L"\\/");
	const size_t dot = cur.find_last_of(L'.');
	std::wstring stem = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? cur.substr(0, dot) : cur;
	// "Board_07" goes on from 8.
	size_t us = stem.find_last_of(L'_');
	int n = 1;
	if (us != std::wstring::npos && us + 1 < stem.size() && (slash == std::wstring::npos || us > slash) &&
		stem.find_first_not_of(L"0123456789", us + 1) == std::wstring::npos) {
		n = _wtoi(stem.c_str() + us + 1);
		stem = stem.substr(0, us);
	}
	for (int i = n + 1; i < 1000; ++i) {
		wchar_t num[8];
		swprintf_s(num, L"_%02d", i);
		const std::wstring f = stem + num + L".jefboard";
		if (GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES)
			return f;
	}
	return L"";
}

// Save Board: writes the board to a new file asked for (never over one that
// is there), the board's file from then on. 1 if saved, 0 if not.
static int BoardSaveDialog(HWND owner)
{
	BoardKeysBack keys;
	wchar_t buf[MAX_PATH] = {0};
	EnterCriticalSection(&gOverlayLock);
	LoadBoard();
	const std::wstring boards = jefstore::Boards();
	const std::wstring next = BoardNextName();
	wcsncpy_s(buf, next.empty() ? L"" : PathFindFileNameW(next.c_str()), _TRUNCATE);
	LeaveCriticalSection(&gOverlayLock);
	for (;;) {
		OPENFILENAMEW of = {sizeof of};
		of.hwndOwner = owner;
		of.lpstrFilter = L"Jef boards (*.jefboard)\0*.jefboard\0";
		of.lpstrFile = buf;
		of.nMaxFile = MAX_PATH;
		of.lpstrDefExt = L"jefboard";
		of.lpstrInitialDir = boards.c_str();
		of.lpstrTitle = L"Jef: Save Board (as a new file)";
		of.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
		if (!GetSaveFileNameW(&of))
			return 0;
		if (GetFileAttributesW(buf) == INVALID_FILE_ATTRIBUTES && !jefstore::File(jefstore::BoardFor(buf, false)))
			break;
		MessageBoxW(owner, L"That file is already there. Save Board only saves to a new file: choose a new name.", L"Jef: Save Board",
			MB_OK | MB_ICONINFORMATION);
	}
	EnterCriticalSection(&gOverlayLock);
	// A destination outside the library is an explicit export. Keep a
	// managed copy for subsequent saves and for the next lab PC.
	const std::wstring managed = jefstore::BoardFor(buf, false);
	const bool ok = SaveBoardTo(buf, false, false) && (managed == buf || SaveBoardTo(managed, false, false));
	if (ok) {
		BoardFileIs(managed);
		gBoardChanged = false;
		SaveBoard(false);
	}
	LeaveCriticalSection(&gOverlayLock);
	ProjectLog(ok ? "board saved to" : "board could not be saved to", managed);
	if (!ok) MessageBoxW(owner, L"Jef could not save the board. Your changes are still open.", L"Jef: Save", MB_OK | MB_ICONWARNING);
	return ok ? 1 : 0;
}

// PureRef boards (.pur), read into the board by Load Board. Two layouts:
// - PureRef 1.x: a header of 224 bytes, the images (PNG), the items (each
//   image item with its 2x2 matrix and position), the folder, then a table
//   from each item's id to its image's offset. Big-endian throughout.
// - PureRef 2.x: a SQLite database (tables images, items, items_images)
//   whose first pages PureRef moved to the end of the file, to make room for
//   its own header there: put back, Windows' own SQLite (winsqlite3.dll)
//   reads it. The transforms are QTransforms as Qt writes them (type 80, a
//   null flag, nine doubles), kept as text, a byte a character.
// Each image's pixel (px, py) lands on the PureRef scene at
// (m11 px + m21 py + dx, m12 px + m22 py + dy); the board shows it unrotated,
// at its scale, round the same centre. Scene units are board pixels.
namespace pur {

struct Xform {
	double m11 = 1, m12 = 0, m21 = 0, m22 = 1, dx = 0, dy = 0;
};

// a, then b
static Xform Then(const Xform& a, const Xform& b)
{
	Xform c;
	c.m11 = a.m11 * b.m11 + a.m12 * b.m21;
	c.m12 = a.m11 * b.m12 + a.m12 * b.m22;
	c.m21 = a.m21 * b.m11 + a.m22 * b.m21;
	c.m22 = a.m21 * b.m12 + a.m22 * b.m22;
	c.dx = a.dx * b.m11 + a.dy * b.m21 + b.dx;
	c.dy = a.dx * b.m12 + a.dy * b.m22 + b.dy;
	return c;
}

struct Image {
	std::vector<unsigned char> bytes;  // the image's file, if the board holds it
	std::wstring path;                 // else the file it links to
	std::wstring name;                 // for the file it is written to
	std::string format;                // "PNG", "JPEG", "WEBP" ... if known
};

struct Place {
	int image = -1;    // index in the images
	Xform t;           // its pixels to the scene
	double z = 0;      // stacking order
	bool centred = false;  // 1.x: t takes pixels from the image's centre
};

struct Bytes {
	const std::vector<unsigned char>& b;
	bool ok = true;
	bool Has(size_t o, size_t n)
	{
		if (o > b.size() || n > b.size() - o)
			ok = false;
		return ok;
	}
	uint64_t U(size_t o, int n)
	{
		if (!Has(o, n))
			return 0;
		uint64_t v = 0;
		for (int i = 0; i < n; ++i)
			v = v << 8 | b[o + i];
		return v;
	}
	uint32_t U32(size_t o) { return static_cast<uint32_t>(U(o, 4)); }
	uint64_t U64(size_t o) { return U(o, 8); }
	double F64(size_t o)
	{
		const uint64_t v = U64(o);
		double d;
		memcpy(&d, &v, 8);
		return d;
	}
	// A string: its byte count (u32), then UTF-16 big-endian.
	std::wstring Str(size_t o, size_t& next)
	{
		const uint32_t n = U32(o);
		next = o + 4 + n;
		if (!Has(o + 4, n))
			return L"";
		std::wstring s;
		for (uint32_t i = 0; i + 1 < n; i += 2)
			s += static_cast<wchar_t>(b[o + 4 + i] << 8 | b[o + 5 + i]);
		return s;
	}
};

static const unsigned char kPng[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
static const unsigned char kIend[12] = {0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};

static bool PngAt(const std::vector<unsigned char>& b, size_t o) { return o + 8 <= b.size() && !memcmp(&b[o], kPng, 8); }

// The end of the PNG at o (past its IEND), or 0.
static size_t PngEnd(const std::vector<unsigned char>& b, size_t o)
{
	auto it = std::search(b.begin() + o, b.end(), kIend, kIend + 12);
	return it == b.end() ? 0 : static_cast<size_t>(it - b.begin()) + 12;
}

static std::wstring FileName(const std::wstring& p)
{
	const size_t s = p.find_last_of(L"\\/");
	std::wstring n = s == std::wstring::npos ? p : p.substr(s + 1);
	const size_t d = n.find_last_of(L'.');
	return d == std::wstring::npos || d == 0 ? n : n.substr(0, d);
}

// PureRef 1.x. False if the file is not one it can read.
static bool Read1(const std::vector<unsigned char>& data, std::vector<Image>& images, std::vector<Place>& places, std::string& why)
{
	Bytes r{data};
	// The images, from offset 224: PNGs, and 4-byte records (a link, or the
	// id of an item whose PNG it shares), up to the first item.
	size_t o = 224;
	auto itemAt = [&](size_t at) {
		const uint32_t len = r.U32(at + 8);
		const uint64_t end = r.U64(at);
		return r.ok && (len == 34 || len == 32) && end > at && end <= data.size();
	};
	while (r.ok && o < data.size() && !itemAt(o)) {
		if (PngAt(data, o)) {
			const size_t e = PngEnd(data, o);
			if (!e) {
				why = "an image without its end";
				return false;
			}
			o = e;
		} else {
			o += 4;
		}
	}
	if (!r.ok || o >= data.size()) {
		why = "no items after the images";
		return false;
	}
	struct Item {
		uint32_t id;
		std::wstring src, name;
		Xform t;
		double z;
	};
	std::vector<Item> items;
	while (r.ok && itemAt(o)) {
		const uint64_t end = r.U64(o);
		const uint32_t len = r.U32(o + 8);
		size_t p = o + 12 + len;
		uint32_t children = 0;
		if (len == 34) {
			Item it;
			bool brute = false;
			if (r.U32(p) == 0) {
				brute = true;
				p += 4;
			}
			if (r.U32(p) == 0xFFFFFFFFu)
				p += 4;
			else
				it.src = r.Str(p, p);
			if (!brute) {
				if (r.U32(p) == 0xFFFFFFFFu)
					p += 4;
				else
					it.name = r.Str(p, p);
			}
			p += 8;
			it.t.m11 = r.F64(p);
			it.t.m12 = r.F64(p + 8);
			it.t.m21 = r.F64(p + 24);
			it.t.m22 = r.F64(p + 32);
			p += 48;
			it.t.dx = r.F64(p);
			it.t.dy = r.F64(p + 8);
			p += 24;
			it.id = r.U32(p);
			p += 4;
			it.z = r.F64(p);
			p += 8 + 48 + 24;
			const uint32_t points = r.U32(p);
			p += 4 + static_cast<size_t>(points) * 20 + 21;
			children = r.U32(p);
			items.push_back(it);
		} else {
			// A text: skipped, with its children.
			r.Str(p, p);
			size_t q = p;
			q += 48 + 16 + 8 + 4 + 8 + 9 + 2 + 9 + 2;
			children = r.U32(q);
		}
		if (children > 100000)
			children = 0;
		o = static_cast<size_t>(end);
		for (uint32_t i = 0; i < children && r.ok; ++i) {
			const uint64_t ce = r.U64(o);
			if (ce <= o || ce > data.size()) {
				why = "a text item's children";
				return false;
			}
			o = static_cast<size_t>(ce);
		}
	}
	if (!r.ok) {
		why = "an item past the end of the file";
		return false;
	}
	// The folder, then each image item's id and its image's offset.
	r.Str(o, o);
	std::map<uint32_t, uint64_t> at;
	for (size_t i = 0; i < items.size() && r.Has(o, 20); ++i, o += 20)
		at[r.U32(o)] = r.U64(o + 4);
	std::map<uint64_t, int> imageAt;  // offset of a PNG -> its index
	for (const Item& it : items) {
		// The PNG it shows: its own, or (followed) the one it shares.
		uint32_t id = it.id;
		int img = -1;
		for (int hop = 0; hop < 16; ++hop) {
			auto f = at.find(id);
			if (f == at.end() || f->second >= data.size())
				break;
			const size_t a = static_cast<size_t>(f->second);
			if (PngAt(data, a)) {
				auto known = imageAt.find(a);
				if (known != imageAt.end()) {
					img = known->second;
				} else if (const size_t e = PngEnd(data, a)) {
					Image im;
					im.bytes.assign(data.begin() + a, data.begin() + e);
					im.format = "PNG";
					im.name = !it.src.empty() ? FileName(it.src) : it.name;
					img = imageAt[a] = static_cast<int>(images.size());
					images.push_back(std::move(im));
				}
				break;
			}
			const uint32_t v = r.U32(a);
			if (v == 0xFFFFFFFFu) {
				// A link: the file at its source.
				Image im;
				im.path = it.src;
				im.name = FileName(it.src);
				img = static_cast<int>(images.size());
				images.push_back(std::move(im));
				break;
			}
			id = v;
		}
		if (img < 0)
			continue;
		Place pl;
		pl.image = img;
		pl.t = it.t;
		pl.z = it.z;
		pl.centred = true;
		places.push_back(pl);
	}
	return true;
}

// Windows' own SQLite, as much of it as this needs.
struct Sqlite {
	HMODULE dll = nullptr;
	int(__stdcall* open)(const char*, void**, int, const char*) = nullptr;
	int(__stdcall* close)(void*) = nullptr;
	int(__stdcall* prepare)(void*, const char*, int, void**, const char**) = nullptr;
	int(__stdcall* step)(void*) = nullptr;
	int(__stdcall* finalize)(void*) = nullptr;
	long long(__stdcall* i64)(void*, int) = nullptr;
	double(__stdcall* dbl)(void*, int) = nullptr;
	const void*(__stdcall* blob)(void*, int) = nullptr;
	const unsigned char*(__stdcall* text)(void*, int) = nullptr;
	int(__stdcall* bytes)(void*, int) = nullptr;
	int(__stdcall* type)(void*, int) = nullptr;
	bool Load()
	{
		dll = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!dll)
			return false;
		auto get = [&](auto& fn, const char* name) {
			fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(dll, name));
			return fn != nullptr;
		};
		return get(open, "sqlite3_open_v2") && get(close, "sqlite3_close") && get(prepare, "sqlite3_prepare_v2") && get(step, "sqlite3_step") &&
			get(finalize, "sqlite3_finalize") && get(i64, "sqlite3_column_int64") && get(dbl, "sqlite3_column_double") &&
			get(blob, "sqlite3_column_blob") && get(text, "sqlite3_column_text") && get(bytes, "sqlite3_column_bytes") &&
			get(type, "sqlite3_column_type");
	}
	~Sqlite()
	{
		if (dll)
			FreeLibrary(dll);
	}
	std::vector<unsigned char> Blob(void* st, int c)
	{
		const void* p = blob(st, c);
		const int n = bytes(st, c);
		return p && n > 0 ? std::vector<unsigned char>(static_cast<const unsigned char*>(p), static_cast<const unsigned char*>(p) + n)
						  : std::vector<unsigned char>();
	}
	std::wstring Text(void* st, int c)
	{
		// All of it: a transform's text has NULs in it.
		const unsigned char* p = text(st, c);
		const int len = bytes(st, c);
		if (!p || len <= 0)
			return L"";
		const int n = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(p), len, nullptr, 0);
		if (n <= 0)
			return L"";
		std::wstring s(n, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char*>(p), len, &s[0], n);
		return s;
	}
	// A transform column: Qt's bytes, as text a byte a character (or a blob).
	bool Xf(void* st, int c, Xform& t)
	{
		std::vector<unsigned char> raw;
		if (type(st, c) == 3) {  // SQLITE_TEXT
			for (wchar_t ch : Text(st, c))
				raw.push_back(static_cast<unsigned char>(ch < 256 ? ch : 0));
		} else {
			raw = Blob(st, c);
		}
		Bytes r{raw};
		if (raw.size() < 77 || r.U32(0) != 80)
			return false;
		const size_t o = 5;
		t.m11 = r.F64(o);
		t.m12 = r.F64(o + 8);
		t.m21 = r.F64(o + 24);
		t.m22 = r.F64(o + 32);
		t.dx = r.F64(o + 48);
		t.dy = r.F64(o + 56);
		return true;
	}
};

// PureRef 2.x.
static bool Read2(const std::vector<unsigned char>& data, std::vector<Image>& images, std::vector<Place>& places, std::string& why)
{
	// The database's first page: the last page-aligned "SQLite format 3".
	static const char kMagic[16] = {'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f', 'o', 'r', 'm', 'a', 't', ' ', '3', 0};
	size_t off = 0;
	bool found = false;
	for (size_t o = 0; o + 100 <= data.size(); o += 512)
		if (!memcmp(&data[o], kMagic, 16)) {
			off = o;
			found = true;
		}
	if (!found) {
		why = "no database in it";
		return false;
	}
	size_t page = static_cast<size_t>(data[off + 16]) << 8 | data[off + 17];
	if (page == 1)
		page = 65536;
	if (page < 512 || off % page) {
		why = "a database page size it does not know";
		return false;
	}
	// The pages moved to the end go back to the front.
	std::vector<unsigned char> db(data.begin() + off, data.end());
	db.resize((db.size() + page - 1) / page * page, 0);
	const size_t moved = db.size();
	if (moved > off) {
		why = "a database shorter than its header";
		return false;
	}
	db.insert(db.end(), data.begin() + moved, data.begin() + off);
	wchar_t dir[MAX_PATH], tmp[MAX_PATH];
	if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"jef", 0, tmp)) {
		why = "no temporary file";
		return false;
	}
	bool wrote = false;
	if (FILE* f = _wfopen(tmp, L"wb")) {
		wrote = fwrite(db.data(), 1, db.size(), f) == db.size();
		fclose(f);
	}
	struct Gone {
		const wchar_t* p;
		~Gone() { DeleteFileW(p); }
	} gone{tmp};
	if (!wrote) {
		why = "the temporary file could not be written";
		return false;
	}
	Sqlite q;
	if (!q.Load()) {
		why = "winsqlite3.dll not there";
		return false;
	}
	char utf8[MAX_PATH * 3] = {0};
	WideCharToMultiByte(CP_UTF8, 0, tmp, -1, utf8, sizeof utf8, nullptr, nullptr);
	void* h = nullptr;
	if (q.open(utf8, &h, 1 /* SQLITE_OPEN_READONLY */, nullptr) != 0) {
		if (h)
			q.close(h);
		why = "the database would not open";
		return false;
	}
	auto each = [&](const char* sql, auto&& row) {
		void* st = nullptr;
		if (q.prepare(h, sql, -1, &st, nullptr) != 0 || !st)
			return false;
		while (q.step(st) == 100 /* SQLITE_ROW */)
			row(st);
		q.finalize(st);
		return true;
	};
	std::map<long long, int> imageOf;
	const bool okImages = each("select id, format, origin, source, data from images", [&](void* st) {
		Image im;
		const std::wstring format = q.Text(st, 1);
		for (wchar_t c : format)
			im.format += static_cast<char>(c < 128 ? c : '?');
		const std::wstring origin = q.Text(st, 2), source = q.Text(st, 3);
		im.bytes = q.Blob(st, 4);
		im.path = !source.empty() ? source : origin;
		im.name = FileName(!origin.empty() ? origin : source);
		imageOf[q.i64(st, 0)] = static_cast<int>(images.size());
		images.push_back(std::move(im));
	});
	struct Item {
		long long parent;
		Xform t;
	};
	std::map<long long, Item> items;
	const bool okItems = each("select id, parent, transform from items", [&](void* st) {
		Item it;
		it.parent = q.i64(st, 1);
		q.Xf(st, 2, it.t);
		items[q.i64(st, 0)] = it;
	});
	const bool okPlaces = each("select ii.id, ii.image, ii.image_transform, i.z from items_images ii join items i on i.id = ii.id", [&](void* st) {
		auto img = imageOf.find(q.i64(st, 1));
		if (img == imageOf.end())
			return;
		Place pl;
		pl.image = img->second;
		q.Xf(st, 2, pl.t);
		pl.z = q.dbl(st, 3);
		// Through the item, then each group it sits in.
		long long id = q.i64(st, 0);
		for (int hop = 0; hop < 64; ++hop) {
			auto it = items.find(id);
			if (it == items.end())
				break;
			pl.t = Then(pl.t, it->second.t);
			id = it->second.parent;
		}
		places.push_back(pl);
	});
	q.close(h);
	if (!okImages || !okItems || !okPlaces) {
		why = "the database's tables are not PureRef's";
		return false;
	}
	return true;
}

static std::wstring Ext(const Image& im)
{
	const std::vector<unsigned char>& b = im.bytes;
	if (b.size() >= 8 && !memcmp(b.data(), kPng, 8))
		return L".png";
	if (b.size() >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
		return L".jpg";
	if (b.size() >= 12 && !memcmp(b.data(), "RIFF", 4) && !memcmp(b.data() + 8, "WEBP", 4))
		return L".webp";
	if (b.size() >= 6 && !memcmp(b.data(), "GIF8", 4))
		return L".gif";
	if (b.size() >= 2 && b[0] == 'B' && b[1] == 'M')
		return L".bmp";
	if (b.size() >= 4 && (!memcmp(b.data(), "II*\0", 4) || !memcmp(b.data(), "MM\0*", 4)))
		return L".tif";
	std::wstring e = L".";
	for (char c : im.format)
		e += static_cast<wchar_t>(tolower(static_cast<unsigned char>(c)));
	return e.size() > 1 ? e : L".img";
}

}  // namespace pur

// An image file's size: GDI+, else Windows' own codecs (WebP and the like).
static bool BoardImageSize(const std::wstring& f, int& w, int& h)
{
	w = h = 0;
	{
		Gdiplus::Image img(f.c_str());
		if (img.GetLastStatus() == Gdiplus::Ok) {
			w = static_cast<int>(img.GetWidth());
			h = static_cast<int>(img.GetHeight());
		}
	}
	if (w <= 0 || h <= 0)
		WicImage(f, w, h, nullptr);
	return w > 0 && h > 0;
}

// A PureRef board into the board, in place of what it holds: the images the
// .pur holds and any readable linked images use the shared image library.
// The board then has no file of its own (Save Board asks for one) and shows
// all of it. Returns the images placed; why says what failed if none.
static int BoardImportPur(const std::wstring& file, std::string& why)
{
	std::vector<unsigned char> data;
	if (FILE* f = _wfopen(file.c_str(), L"rb")) {
		_fseeki64(f, 0, SEEK_END);
		const long long n = _ftelli64(f);
		_fseeki64(f, 0, SEEK_SET);
		if (n > 0 && n < (2LL << 30)) {
			data.resize(static_cast<size_t>(n));
			if (fread(data.data(), 1, data.size(), f) != data.size())
				data.clear();
		}
		fclose(f);
	}
	if (data.size() < 256) {
		why = "the file could not be read";
		return 0;
	}
	std::vector<pur::Image> images;
	std::vector<pur::Place> places;
	pur::Bytes r{data};
	size_t next = 0;
	const std::wstring version = r.Str(0, next);
	const bool v1 = !version.empty() && version[0] == L'1';
	std::string why1;
	bool ok = v1 ? pur::Read1(data, images, places, why1) : pur::Read2(data, images, places, why1);
	if (!ok) {
		// The other layout, in case the version says little.
		images.clear();
		places.clear();
		std::string why2;
		ok = v1 ? pur::Read2(data, images, places, why2) : pur::Read1(data, images, places, why2);
		if (!ok) {
			why = "PureRef ";
			for (wchar_t c : version)
				why += static_cast<char>(c < 128 ? c : '?');
			why += ": " + why1;
			return 0;
		}
	}
	char line[512];
	sprintf_s(line, "board import: PureRef %ls, %zu images, %zu placed", version.c_str(), images.size(), places.size());
	ProjectLog(line, file);
	StartGdiplus();
	std::vector<std::wstring> paths(images.size());
	std::vector<int> ws(images.size()), hs(images.size());
	for (size_t i = 0; i < images.size(); ++i) {
		pur::Image& im = images[i];
		std::wstring f;
		if (!im.bytes.empty()) {
			std::wstring name;
			for (wchar_t c : im.name)
				name += wcschr(L"\\/:*?\"<>|", c) || c < 32 ? L'_' : c;
			if (name.empty())
				name = L"image";
			const std::wstring ext = pur::Ext(im);
			paths[i] = jefstore::EmbeddedImage(name + ext, im.bytes);
			f = jefstore::ImagePath(paths[i]);
		} else {
			f = im.path;
			std::replace(f.begin(), f.end(), L'/', L'\\');
		}
		if (f.empty() || !BoardImageSize(f, ws[i], hs[i])) {
			ProjectLog("board import: image not found or not readable:", f);
			paths[i].clear();
			continue;
		}
		if (paths[i].empty()) paths[i] = jefstore::StoreImage(f);
	}
	std::stable_sort(places.begin(), places.end(), [](const pur::Place& a, const pur::Place& b) { return a.z < b.z; });
	std::vector<BoardItem> board;
	for (const pur::Place& p : places) {
		const int i = p.image;
		if (i < 0 || i >= static_cast<int>(paths.size()) || paths[i].empty())
			continue;
		const int w = ws[i], h = hs[i];
		// Its centre on the scene, and its scale.
		const double lx = p.centred ? 0 : w * 0.5, ly = p.centred ? 0 : h * 0.5;
		const double cx = p.t.m11 * lx + p.t.m21 * ly + p.t.dx, cy = p.t.m12 * lx + p.t.m22 * ly + p.t.dy;
		const double s = sqrt(p.t.m11 * p.t.m11 + p.t.m12 * p.t.m12);
		if (!(s > 1e-6) || !std::isfinite(cx) || !std::isfinite(cy))
			continue;
		BoardItem b;
		char utf8[MAX_PATH * 3] = {0};
		WideCharToMultiByte(CP_UTF8, 0, paths[i].c_str(), -1, utf8, sizeof utf8, nullptr, nullptr);
		b.path = utf8;
		b.w = w;
		b.h = h;
		b.s = s;
		b.x = cx - w * s * 0.5;
		b.y = cy - h * s * 0.5;
		board.push_back(b);
	}
	if (board.empty()) {
		why = "none of its images could be read";
		return 0;
	}
	// A scene too big for the board's zoom: made smaller, evenly.
	double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
	for (const BoardItem& b : board) {
		x0 = std::min(x0, b.x);
		y0 = std::min(y0, b.y);
		x1 = std::max(x1, b.x + b.w * b.s);
		y1 = std::max(y1, b.y + b.h * b.s);
	}
	const double span = std::max(x1 - x0, y1 - y0), k = span > 8000 ? 8000 / span : 1;
	for (BoardItem& b : board) {
		b.x = (b.x - x0) * k;
		b.y = (b.y - y0) * k;
		b.s *= k;
	}
	EnterCriticalSection(&gOverlayLock);
	BoardOpen(L"");
	gBoard = board;
	gBoardCount = static_cast<LONG>(gBoard.size());
	BoardHistoryReset();  // like a board loaded: its history starts here
	SaveBoard();
	RECT cr = {};
	if (gBoardWnd)
		GetClientRect(gBoardWnd, &cr);
	BoardFit(cr.right > 0 ? cr.right : 800, cr.bottom > kBoardBarHeight ? cr.bottom - kBoardBarHeight : 600);
	BoardRedraw();
	LeaveCriticalSection(&gOverlayLock);
	sprintf_s(line, "board import: %zu images on the board", board.size());
	ProjectLog(line, jefstore::Images());
	return static_cast<int>(board.size());
}

// Load Board: a board file asked for, into the working copy. If the board
// has changes not saved, asks first: save them (to a new file) and go on,
// go on without saving, or cancel. 1 if loaded, 0 if not.
static int BoardLoadDialog(HWND owner)
{
	BoardKeysBack keys;
	EnterCriticalSection(&gOverlayLock);
	LoadBoard();
	const bool changed = gBoardChanged && !gBoard.empty();
	LeaveCriticalSection(&gOverlayLock);
	if (changed) {
		const int a = MessageBoxW(owner,
			L"The board has changes that are not saved.\n\n"
			L"Yes: save them to a new file, then load.\n"
			L"No: load without saving them.\n"
			L"Cancel: keep the board as it is.",
			L"Jef: Load Board", MB_YESNOCANCEL | MB_ICONWARNING | MB_TASKMODAL);
		if (a == IDCANCEL || (a == IDYES && !BoardSaveDialog(owner)))
			return 0;
	}
	wchar_t buf[MAX_PATH] = {0};
	OPENFILENAMEW of = {sizeof of};
	of.hwndOwner = owner;
	of.lpstrFilter = L"Boards (*.jefboard;*.pur)\0*.jefboard;*.pur\0Jef boards (*.jefboard)\0*.jefboard\0PureRef boards (*.pur)\0*.pur\0All files\0*.*\0";
	of.lpstrFile = buf;
	of.nMaxFile = MAX_PATH;
	const std::wstring boards = jefstore::Boards();
	of.lpstrInitialDir = boards.c_str();
	of.lpstrTitle = L"Jef: Load Board (Jef or PureRef)";
	of.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
	if (!GetOpenFileNameW(&of))
		return 0;
	const size_t len = wcslen(buf);
	if (len > 4 && !_wcsicmp(buf + len - 4, L".pur")) {
		// A PureRef board: its images onto the board, in place of these.
		std::string why;
		if (BoardImportPur(buf, why) > 0)
			return 1;
		ProjectLog(("board import failed: " + why).c_str(), buf);
		const std::wstring text = L"Jef could not read that PureRef board:\n\n" + std::wstring(why.begin(), why.end());
		MessageBoxW(owner, text.c_str(), L"Jef: Load Board", MB_OK | MB_ICONWARNING | MB_TASKMODAL);
		return 0;
	}
	EnterCriticalSection(&gOverlayLock);
	BoardOpen(buf);
	BoardRedraw();
	LeaveCriticalSection(&gOverlayLock);
	ProjectLog("board loaded from", buf);
	return 1;
}

static int BoardFileDialog(HWND owner, bool save) { return save ? BoardSaveDialog(owner) : BoardLoadDialog(owner); }

// New: a new, empty board with no file. If the board has changes not saved,
// asks first, as Load Board does. A saved board's file stays as it is, for
// the ZBrush projects that name it. 1 if a new board was started, 0 if not.
static int BoardNewDialog(HWND owner)
{
	BoardKeysBack keys;
	EnterCriticalSection(&gOverlayLock);
	LoadBoard();
	const bool changed = gBoardChanged && !gBoard.empty();
	LeaveCriticalSection(&gOverlayLock);
	if (changed) {
		const int a = MessageBoxW(owner,
			L"The board has changes that are not saved.\n\n"
			L"Yes: save them to a new file, then start a new board.\n"
			L"No: start a new board without saving them.\n"
			L"Cancel: keep the board as it is.",
			L"Jef: New Board", MB_YESNOCANCEL | MB_ICONWARNING | MB_TASKMODAL);
		if (a == IDCANCEL || (a == IDYES && !BoardSaveDialog(owner)))
			return 0;
	}
	EnterCriticalSection(&gOverlayLock);
	BoardOpen(L"");
	BoardRedraw();
	LeaveCriticalSection(&gOverlayLock);
	ProjectLog("board: new board", L"");
	return 1;
}

// Every image off the board open now, as one change (Ctrl+Z puts them back);
// the board keeps its file, which changes only when saved. Caller holds
// gOverlayLock.
static void BoardClearLocked()
{
	LoadBoard();
	if (gBoard.empty())
		return;
	gBoard.clear();
	gBoardCount = 0;
	gBoardItem = -1;
	gBoardDrag = 0;
	SaveBoard(true);
	BoardRedraw();
	ProjectLog("board: cleared", BoardFile());
}

// Clear: asks first, then BoardClearLocked. 1 if cleared, 0 if not.
static int BoardClearDialog(HWND owner)
{
	BoardKeysBack keys;
	EnterCriticalSection(&gOverlayLock);
	LoadBoard();
	const bool empty = gBoard.empty();
	LeaveCriticalSection(&gOverlayLock);
	if (empty || MessageBoxW(owner,
			L"Take every image off the board?\n\n"
			L"Ctrl+Z over the board puts them back.",
			L"Jef: Clear Board", MB_OKCANCEL | MB_ICONWARNING | MB_TASKMODAL) != IDOK)
		return 0;
	EnterCriticalSection(&gOverlayLock);
	BoardClearLocked();
	LeaveCriticalSection(&gOverlayLock);
	return 1;
}

// Save: the board to its own file, over what was saved there; a board with
// no file yet asks for one (Save As), as PureRef's Save does. 1 if saved.
static int BoardSaveCurrent(HWND owner)
{
	EnterCriticalSection(&gOverlayLock);
	LoadBoard();
	const std::wstring file = BoardFile();
	bool ok = false;
	if (!file.empty()) {
		ok = SaveBoardTo(file);
		if (ok) {
			gBoardChanged = false;
			SaveBoard(false);
			BoardRedraw();
		}
	}
	LeaveCriticalSection(&gOverlayLock);
	if (file.empty())
		return BoardSaveDialog(owner);
	ProjectLog(ok ? "board saved to its file" : "board could not be saved to its file", file);
	if (!ok)
		MessageBoxW(owner, (L"Jef could not save the board to\n" + file).c_str(), L"Jef: Save", MB_OK | MB_ICONWARNING | MB_TASKMODAL);
	return ok ? 1 : 0;
}

// What the board's bar needs to show: the board's name, whether it has
// changes not saved, and whether Save can do anything.
struct BoardBarState {
	std::wstring name;
	bool changed = false, canSave = false;
};

// Caller holds gOverlayLock.
static BoardBarState BoardBar()
{
	BoardBarState b;
	const std::wstring& file = BoardFile();
	if (!file.empty()) {
		const size_t slash = file.find_last_of(L"\\/");
		b.name = slash == std::wstring::npos ? file : file.substr(slash + 1);
		const size_t dot = b.name.find_last_of(L'.');
		if (dot != std::wstring::npos && dot > 0)
			b.name.resize(dot);
	} else {
		b.name = L"Untitled board";
	}
	b.changed = gBoardChanged && (!gBoard.empty() || !file.empty());
	b.canSave = b.changed;
	return b;
}

// ZBrush closing with the board's changes not saved: asked first, as PureRef
// asks ("Ask every time", its default). Yes saves (Save), No closes without,
// Cancel keeps ZBrush open. ZBrush's window, subclassed on its UI thread.
static LRESULT CALLBACK BoardZBrushProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR)
{
	if (msg == WM_CLOSE) {
		EnterCriticalSection(&gOverlayLock);
		LoadBoard();
		const BoardBarState b = BoardBar();
		LeaveCriticalSection(&gOverlayLock);
		ProjectLog(b.changed ? "zbrush closing; the board has changes not saved: asking" : "zbrush closing; the board has nothing to save", L"");
		if (b.changed) {
			const std::wstring text = L"The board (" + b.name +
				L") has changes that are not saved.\n\n"
				L"Yes: save them, then close ZBrush.\n"
				L"No: close ZBrush without saving them.\n"
				L"Cancel: keep ZBrush open.";
			const int a = MessageBoxW(wnd, text.c_str(), L"Jef: Board", MB_YESNOCANCEL | MB_ICONWARNING | MB_TASKMODAL);
			if (a == IDCANCEL || (a == IDYES && !BoardSaveCurrent(wnd))) {
				ProjectLog("zbrush close cancelled for the board", L"");
				return 0;
			}
		}
	} else if (msg == WM_NCDESTROY) {
		RemoveWindowSubclass(wnd, BoardZBrushProc, id);
	}
	return DefSubclassProc(wnd, msg, wp, lp);
}

// The question for a ZBrush project opened while the board had changes not
// saved: save them (to a new file) and open the project's board, open it
// without saving, or keep the board as it is. ZBrush's UI thread.
static void BoardAsk()
{
	BoardKeysBack keys;
	EnterCriticalSection(&gOverlayLock);
	const bool pending = gBoardAskPending;
	const std::wstring file = gBoardAskFile;
	gBoardAskPending = false;
	LeaveCriticalSection(&gOverlayLock);
	if (!pending)
		return;
	HWND owner = gZBrushWnd;
	const std::wstring what = file.empty() ? L"a new, empty board" : L"its own board";
	const std::wstring text = L"The ZBrush project you opened comes with " + what +
		L", but the board has changes that are not saved.\n\n"
		L"Yes: save them to a new file, then open the project's board.\n"
		L"No: open the project's board without saving them.\n"
		L"Cancel: keep the board as it is.";
	const int a = MessageBoxW(owner, text.c_str(), L"Jef: Board", MB_YESNOCANCEL | MB_ICONWARNING | MB_TASKMODAL);
	if (a == IDCANCEL || (a == IDYES && !BoardSaveDialog(owner))) {
		ProjectLog("board kept; the zbrush project's board not opened:", file);
		return;
	}
	EnterCriticalSection(&gOverlayLock);
	BoardOpen(file);
	BoardRedraw();
	LeaveCriticalSection(&gOverlayLock);
	ProjectLog("board opened with the zbrush project:", file);
}

// BoardAsk once ZBrush has finished opening the project: a timer on ZBrush's
// UI thread (where ZBrush reads its files), run by its message loop.
static void BoardAskSoon()
{
	DWORD ui = gZBrushWnd ? GetWindowThreadProcessId(gZBrushWnd, nullptr) : 0;
	if (ui && ui != GetCurrentThreadId()) {
		// Read on another thread: asked from the board's window, or the
		// overlay's redraw, on ZBrush's UI thread.
		if (gBoardWnd)
			PostMessageW(gBoardWnd, WM_RS_BOARDASK, 0, 0);
		return;
	}
	static UINT_PTR timer = 0;
	if (timer)
		return;
	timer = SetTimer(nullptr, 0, 300, [](HWND, UINT, UINT_PTR id, DWORD) {
		KillTimer(nullptr, id);
		timer = 0;
		BoardAsk();
	});
}

// Copies Jef into ZBrush's start-up plugin folder (ZStartup\ZPlugs64, or
// 2027's ZData\ZPlugs64; Jef.zsc there as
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
	// The folder ZBrush loads its plugins from as it starts: ZStartup\ZPlugs64
	// up to 2025, ZData\ZPlugs64 from 2027 (which has no ZStartup: Jef found
	// no folder there and had to be loaded by hand at every start).
	std::wstring plugs;
	for (const wchar_t* sub : {L"ZStartup\\ZPlugs64\\", L"ZData\\ZPlugs64\\"})
		if (plugs.empty() && IsFolder(FolderOf(exe) + sub))
			plugs = FolderOf(exe) + sub;
	if (plugs.empty())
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
// current codes ("show build c0 .. c9", ZBrush's codes: the key's lower-case
// character + 256 Shift + 512 Ctrl + 1024 Alt) and applies the result with
// ISetHotkey ("get i"). Set ones are kept in hotkeys.txt ("saved i", -1 when
// there is none), which the script applies at every start.
// ---------------------------------------------------------------------------
static const int kHotkeyCount = 11, kAddCurrentHotkey = 8, kBoardSwitchHotkey = 9, kBoardWideHotkey = 10;
static const wchar_t* const kHotkeyNames[kHotkeyCount] = {
	L"Overlay", L"Overlay Off", L"Classic Mode", L"PureRef Mode", L"Swap Side",
	L"Move + Scale Gizmo", L"Auto Fit to Model", L"Multiview", L"Add to Current View", L"Switch Mode", L"Board Widescreen"};
// Swap Side is Ctrl+Alt+W: Ctrl+Alt+S is ZBrush's File:Save Next (build 338's
// log: of the Ctrl+Alt letters ZBrush uses only G, S and T).
static const int kHotkeyDefaults[kHotkeyCount] = {1647, 1903, 1635, 1648, 1655, 1633, 1638, 1645, 1644, 256 | 'w', 256 | 'e'};

static struct HotkeyDlg {
	int code[kHotkeyCount] = {};
	int start[kHotkeyCount] = {};
	int scriptBuild = 0;
	int capture = -1;      // the row being set, or -1
	int pending = -1;      // the code chosen in the popup (0 = none), -1 none yet
	int hover = -1;        // row under the mouse; 100 Defaults, 101 Close
	UINT heldVk = 0;       // the ordinary prefix, retained between binding rows while held
	UINT lastKeyVk = 0;    // the last committed suffix, ignored as a prefix until it is released
	UINT pendingVk = 0;    // the key that supplied the current pending shortcut
	bool done = false;
	std::wstring note, error;
	std::wstring taken[kHotkeyCount];  // the ZBrush item each row's key is also on ("" none)
	double s = 1;          // DPI scale
	HFONT font = nullptr, bold = nullptr, big = nullptr, small = nullptr;
} gHk;

// The symbol keys (; = , - . / ` [ \ ] ' and the one by left Shift): ZBrush
// codes them by their virtual key, not their character.
static bool HotkeyOem(int vk) { return (vk >= 0xBA && vk <= 0xC0) || (vk >= 0xDB && vk <= 0xDF) || vk == 0xE2; }

// A key code's last part as shown: letters upper case, symbol keys by the
// character they type.
static wchar_t HotkeyKeyText(int c)
{
	if (HotkeyOem(c)) {
		const UINT ch = MapVirtualKeyW(static_cast<UINT>(c), MAPVK_VK_TO_CHAR) & 0x7FFF;
		return ch > 32 && ch < 127 ? static_cast<wchar_t>(ch) : L'?';
	}
	return static_cast<wchar_t>(c >= 'a' && c <= 'z' ? c - 32 : c);
}

// A key code with a symbol key by its character (builds 401-402: [ as 91, ]
// as 93) given the symbol key's virtual key, as ZBrush codes it; any other
// code as it is.
static int HotkeyFromChar(int code)
{
	if (code <= 0)
		return code;
	int mods = code & 0x700;
	auto fix = [&](int c) {
		if (c > 32 && c < 127 && !isalnum(c)) {
			const SHORT v = VkKeyScanW(static_cast<WCHAR>(c));
			if (v != -1 && HotkeyOem(v & 0xFF)) {
				mods |= v & 0x700;
				return v & 0xFF;
			}
		}
		return c;
	};
	const int first = fix((code >> 16) & 255), second = fix(code & 255);
	return (first << 16) | mods | second;
}

static std::wstring HotkeyText(int code)
{
	if (code <= 0)
		return L"None";
	std::wstring t;
	// A two-key hotkey (hold the first, press the second): the first key's
	// character in bits 16-23, shown first ("F+G").
	if (const int first = (code >> 16) & 255) {
		t += HotkeyKeyText(first);
		t += L"+";
	}
	if (code & 512)
		t += L"Ctrl+";
	if (code & 1024)
		t += L"Alt+";
	if (code & 256)
		t += L"Shift+";
	t += HotkeyKeyText(code & 255);
	return t;
}

// ZBrush's own hotkey tables asked who has a key (zbn::HotkeyOwner), guarded.
static bool SafeHotkeyOwner(int code, char* out, size_t n)
{
	__try {
		return zbn::HotkeyOwner(code, out, n);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		if (n)
			out[0] = 0;
		return false;
	}
}

// ZBrush's windows searched for the items a key is on (zbn::ItemsWithKey),
// guarded: -1 if not found or it failed.
static int SafeItemsWithKey(int code, char (*out)[256], int max)
{
	__try {
		return zbn::ItemsWithKey(code, out, max);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return -1;
	}
}

// The paths of the ZBrush items that also have this key ("Tool:...", comma
// separated), or "" when none does but Jef's own. Every item with it, as
// ZBrush's key handling finds them; ZBrush's hotkey tables (the ones you set
// and its standard ones) too, in case. Ctrl+Alt+M is on an item and in
// neither table (build 330 missed it).
static std::wstring HotkeyTaken(int code)
{
	if (code <= 0 || code > 0xFFFF)
		return {};  // ZBrush does not have our two-key hotkeys
	const int canonical = HotkeyFromChar(code);
	const int key = canonical & 255, mods = canonical & 0x700;
	std::vector<int> codes = {canonical};
	auto addCode = [&](int c) {
		if (std::find(codes.begin(), codes.end(), c) == codes.end())
			codes.push_back(c);
	};
	addCode(code);
	if (HotkeyOem(key)) {
		// ZBrush's older entries may use characters, including '+' for
		// Shift+=. MapVirtualKey also covers the second backslash key.
		const UINT base = MapVirtualKeyW(key, MAPVK_VK_TO_CHAR) & 0x7FFF;
		if (base > 32 && base < 127)
			addCode(mods | base);
		for (WCHAR c = 33; c < 127; ++c) {
			if (isalnum(c))
				continue;
			const SHORT v = VkKeyScanW(c);
			if (v == -1 || (mods & (v & 0x700)) != (v & 0x700))
				continue;
			const int vk = v & 255;
			if (vk == key || (base && HotkeyOem(vk) && (MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0x7FFF) == base))
				addCode((mods & ~(v & 0x700)) | c);
		}
	}

	std::wstring out;
	// On UK and US layouts this physical key controls ZBrush's canvas
	// gesture. It is not listed as a binding on an interface item.
	const wchar_t symbol = HotkeyKeyText(key);
	if (key == VK_OEM_3 && (symbol == L'\'' || symbol == 96) && !(mods & (512 | 1024)))
		out = L"canvas layer selection and panning";

	std::vector<std::string> said;
	auto append = [&](const char* path) {
		if (!*path || _strnicmp(path, "JEF:", 4) == 0)
			return;
		for (const std::string& p : said)
			if (_stricmp(path, p.c_str()) == 0)
				return;
		said.emplace_back(path);
		wchar_t w[256];
		if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 256) > 0) {
			if (!out.empty())
				out += L", ";
			out += w;
		}
	};
	for (int c : codes) {
		char found[8][256];
		const int n = SafeItemsWithKey(c, found, 8);
		for (int i = 0; i < n; ++i)
			append(found[i]);
		char table[256];
		if (SafeHotkeyOwner(c, table, sizeof table))
			append(table);
	}
	return out;
}

// Every row's key checked against ZBrush's, and the taken ones logged.
static void HkCheckTaken()
{
	for (int i = 0; i < kHotkeyCount; ++i) {
		std::wstring t = HotkeyTaken(gHk.code[i]);
		if (!t.empty() && t != gHk.taken[i]) {
			char line[400];
			sprintf_s(line, "about + hotkeys: %ls (%ls) is also ZBrush's hotkey for %ls", kHotkeyNames[i], HotkeyText(gHk.code[i]).c_str(), t.c_str());
			ProjectLog(line, L"");
		}
		gHk.taken[i] = std::move(t);
	}
}

static int HotkeyMods()
{
	return (GetKeyState(VK_SHIFT) < 0 ? 256 : 0) | (GetKeyState(VK_CONTROL) < 0 ? 512 : 0) | (GetKeyState(VK_MENU) < 0 ? 1024 : 0);
}

// The code ZBrush gives a key: letters lower case, digits, and the symbol
// keys by their virtual key ([ is 219: ZBrush takes 91 as the Windows key,
// build 402). 0 for keys ZBrush has no code for.
static int HotkeyChar(UINT vk)
{
	if (vk >= 'A' && vk <= 'Z')
		return static_cast<int>(vk - 'A' + 'a');
	if (vk >= '0' && vk <= '9')
		return static_cast<int>(vk);
	if (HotkeyOem(static_cast<int>(vk)))
		return MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) ? static_cast<int>(vk) : 0;
	const UINT c = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0x7FFF;
	return c > 32 && c < 127 && !(c >= 'A' && c <= 'Z') ? static_cast<int>(c) : 0;
}

static std::wstring HotkeyFile() { return jefstore::Settings() + L"hotkeys.txt"; }

static bool HotkeyLoad(int out[kHotkeyCount])
{
	FILE* f = jefstore::OpenRead(HotkeyFile(), L"r");
	if (!f)
		return false;
	// A file from before a hotkey was added has fewer: the rest are not set.
	int read = 0;
	for (int i = 0; i < kHotkeyCount; ++i)
		if (read == i && fscanf(f, "%d", &out[i]) == 1)
			++read, out[i] = HotkeyFromChar(out[i]);
		else
			out[i] = -1;
	fclose(f);
	return read > 0;
}

// The Ctrl+Alt letters no ZBrush item has (by the check that marks keys red),
// in the log, for choosing a free one. As ZBrush starts and in About +
// Hotkeys.
static void LogSpareKeys()
{
	std::string spare = "hotkeys: Ctrl+Alt letters ZBrush does not use:";
	for (int c = 'a'; c <= 'z'; ++c)
		if (HotkeyTaken(1536 | c).empty())
			spare += std::string(" ") + static_cast<char>(c - 32);
	ProjectLog(spare.c_str(), L"");
}

// As ZBrush starts: which of Jef's keys (set in About + Hotkeys, else the
// defaults) ZBrush also uses, in the log.
static void LogTakenHotkeys()
{
	int saved[kHotkeyCount];
	const bool have = HotkeyLoad(saved);
	char test[8], none[1][256];
	const bool tables = SafeHotkeyOwner(0, test, sizeof test), items = SafeItemsWithKey(0, none, 1) >= 0;
	ProjectLog(!tables && !items ? "hotkeys: neither ZBrush's items nor its hotkey tables found, keys not checked"
		: !items ? "hotkeys: ZBrush's items not searched (not found), only its hotkey tables"
		: !tables ? "hotkeys: ZBrush's hotkey tables not found, only its items searched" : "hotkeys: ZBrush's items and hotkey tables searched", L"");
	if (!tables && !items)
		return;
	int taken = 0;
	for (int i = 0; i < kHotkeyCount; ++i) {
		const int code = have && saved[i] >= 0 ? saved[i] : kHotkeyDefaults[i];
		const std::wstring t = HotkeyTaken(code);
		if (t.empty())
			continue;
		++taken;
		char line[400];
		sprintf_s(line, "hotkeys: %ls (%ls) is also ZBrush's hotkey for %ls", kHotkeyNames[i], HotkeyText(code).c_str(), t.c_str());
		ProjectLog(line, L"");
	}
	char line[80];
	sprintf_s(line, "hotkeys: %d of Jef's %d keys are also ZBrush's", taken, kHotkeyCount);
	ProjectLog(line, L"");
	LogSpareKeys();
}

// Each hotkey's button, by row.
static const char* const kHotkeyItems[kHotkeyCount] = {"JEF:Overlay", "JEF:Overlay Off", "JEF:Classic Mode", "JEF:PureRef Mode", "JEF:Swap Side",
	"JEF:Move + Scale Gizmo", "JEF:Auto Fit to Model", "JEF:PureRef:Multiview", "JEF:Load References", "JEF:Switch Mode",
	"JEF:Board Widescreen"};

static std::atomic<uintptr_t> gJefKeyItems[kHotkeyCount] = {};
static std::atomic<int> gJefHotkeySettings[kHotkeyCount] = {};
static std::atomic<int> gJefProjectHotkeys[kHotkeyCount] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};

static void RefreshJefHotkeySettings()
{
	int saved[kHotkeyCount];
	const bool have = HotkeyLoad(saved);
	for (int i = 0; i < kHotkeyCount; ++i)
		gJefHotkeySettings[i].store(have ? saved[i] : -1);
}

static int ItemHotkey(uintptr_t item)
{
	uint16_t key = 0;
	const uint32_t at = zbn::S().oItemKey;
	return item && at && zbn::Get(item + at, key) ? HotkeyFromChar(key) : 0;
}

// A ZBrush project can replace the entire interface hotkey set with its own.
// Recover Jef's lost bindings once for that load. If only one key is removed
// from a working interface, leave the user's change alone.
static void RefreshJefProjectHotkeys()
{
	static unsigned recovered = 0;
	static bool sawNativeKeys = false;
	static int lastNative[kHotkeyCount] = {};
	int native[kHotkeyCount] = {};
	bool anyNative = false;
	for (int i = 0; i < kHotkeyCount; ++i) {
		if (i != kAddCurrentHotkey)
			native[i] = ItemHotkey(gJefKeyItems[i].load());
		anyNative = anyNative || native[i] != 0;
	}

	const unsigned project = gJefHotkeyProjectLoad.load();
	if (project != recovered && !anyNative) {
		for (int i = 0; i < kHotkeyCount; ++i) {
			const int previous = gJefProjectHotkeys[i].load();
			const int code = sawNativeKeys ? lastNative[i] : kHotkeyDefaults[i];
			gJefProjectHotkeys[i].store(previous >= 0 ? previous : code);
		}
		recovered = project;
		ProjectLog("hotkeys: restored Jef bindings after the project cleared ZBrush's interface shortcuts", L"");
	}
	if (anyNative) {
		sawNativeKeys = true;
		for (int i = 0; i < kHotkeyCount; ++i) {
			if (native[i])
				gJefProjectHotkeys[i].store(-1);
			if (native[i] || gJefProjectHotkeys[i].load() < 0)
				lastNative[i] = native[i];
		}
	}
}

static int JefHotkeyCode(int i)
{
	const int saved = gJefHotkeySettings[i].load();
	if (i == kAddCurrentHotkey)
		return saved >= 0 ? saved : kHotkeyDefaults[i];
	if (saved > 0xFFFF)
		return saved;
	const int native = ItemHotkey(gJefKeyItems[i].load());
	if (native)
		return native;
	const int recovered = gJefProjectHotkeys[i].load();
	if (recovered < 0)
		return 0;
	return saved >= 0 ? saved : recovered;
}

static int JefHotkeyRow(int code)
{
	if (code > 0)
		for (int i = 0; i < kHotkeyCount; ++i)
			if (JefHotkeyCode(i) == code)
				return i;
	return -1;
}

static bool SafeItemCanRun(uintptr_t item);

// Only Overlay and Overlay Off can consume a shortcut while waiting.
static bool OverlayAllowsKey(int row) { return row < 2 || !gOverlayWaiting; }

static bool JefChordStarts(int code)
{
	const int ch = code & 255, mods = code & 0x700;
	for (int i = 0; i < kHotkeyCount; ++i) {
		const int binding = gJefHotkeySettings[i].load();
		if (OverlayAllowsKey(i) && binding > 0xFFFF && ((binding >> 16) & 255) == ch && (binding & 0x700) == mods &&
			SafeItemCanRun(gJefKeyItems[i].load()))
			return true;
	}
	return false;
}

// Jef's hotkeys are taken by its key hook, by the keys Windows says are down,
// and their buttons run on ZBrush's thread as ZBrush runs an item for its
// hotkey:
// - With Shift, Ctrl or Alt held from one press to the next, as Ctrl+C and
//   Ctrl+V work in Windows: ZBrush loses them after a hotkey's button runs
//   and takes the key alone (Ctrl+Alt+M, then M with Ctrl and Alt still
//   down, opened Quick Pick).
// - Two keys (hold F, press G), which ZBrush's hotkeys cannot be: the first
//   key waits for the second. If the chord is unused, the first key runs
//   its single-key Jef binding or goes to ZBrush.
// - Never what ZBrush would give to something being typed in (zbn::KeysToText),
//   a key whose button ZBrush would not run now (hidden in this mode: the key
//   is ZBrush's then), or a key with another window in front (About +
//   Hotkeys choosing one).
// The buttons' records are looked up on ZBrush's thread (a timer of the
// keys' window, made as the script starts) and read by the hook.
static const UINT WM_RS_JEFKEY = WM_APP + 46;
static HWND gJefKeyWnd = nullptr, gJefKeyMain = nullptr;
static int CompatEditMode();
static constexpr UINT_PTR kOverlayWaitTimer = 2;
static constexpr LPARAM kOverlayReadyDispatch = 3;
static bool gEditSeen = false;
static uint64_t gEditProject = 0;
static unsigned gOverlayUnavailableSamples = 0;

// The ZBrush UI thread owns both the timer and the ZScript switch.
// A request made before native lookup completes is picked up by JefKeyInstall.
static void SetOverlayWaiting(bool wait)
{
	gEditSeen = false;
	gOverlayUnavailableSamples = 0;
	gOverlayWaiting = wait;
	if (!gJefKeyWnd) return;
	if (wait) SetTimer(gJefKeyWnd, kOverlayWaitTimer, 125, nullptr);
	else KillTimer(gJefKeyWnd, kOverlayWaitTimer);
}

// ZScript queries the current shortcut each time it shows these instructions.
// Native ZBrush codes differ from Jef's two-key chords. Never guess a
// shortcut for an unbound item, a popup sequence or an unknown key.
static std::wstring ControlLabel(const wchar_t* name, double binding)
{
	if (!(binding > 0 && binding <= 0x7ff) || binding != std::floor(binding))
		return name;
	const int code = static_cast<int>(binding), key = code & 255;
	std::wstring keyName;
	if ((key >= 'a' && key <= 'z') || (key >= '0' && key <= '9'))
		keyName = HotkeyKeyText(key);
	else if (key >= 80 && key <= 91)
		keyName = L"F" + std::to_wstring(key - 79);
	else if (HotkeyOem(key)) {
		const UINT symbol = MapVirtualKeyW(key, MAPVK_VK_TO_CHAR) & 0xffff;
		if (symbol <= 32 || symbol == 127)
			return name;
		keyName = static_cast<wchar_t>(symbol);
	} else if (key >= 33 && key <= 126 && !(key >= 'A' && key <= 'Z'))
		keyName = static_cast<wchar_t>(key);
	else {
		switch (key) {
		case 8: keyName = L"Backspace"; break;
		case 9: keyName = L"Tab"; break;
		case 13: keyName = L"Enter"; break;
		case 27: keyName = L"Esc"; break;
		case 32: keyName = L"Space"; break;
		case 252: keyName = L"Left"; break;
		case 253: keyName = L"Up"; break;
		case 254: keyName = L"Right"; break;
		case 255: keyName = L"Down"; break;
		default: return name;
		}
	}
	std::wstring label = std::wstring(name) + L" (";
	if (code & 512) label += L"Ctrl+";
	if (code & 1024) label += L"Alt+";
	if (code & 256) label += L"Shift+";
	return label + keyName + L")";
}

static uintptr_t SafeHotkeyItem(const char* path);

// Positions refer to ZBrush's client area, independent of monitor origin.
// Empty means there was no verified visible button in the current layout.
static const wchar_t* ControlPosition(uintptr_t item, int width, int height, uintptr_t* bar = nullptr)
{
	zbn::MenuRect r = {};
	if (!zbn::ShownItemRect(item, width, height, r, bar)) return L"";
	const int col = static_cast<int>(1.5 * (r.x0 + r.x1) / width);
	const int row = static_cast<int>(1.5 * (r.y0 + r.y1) / height);
	static const wchar_t* const places[3][3] = {
		{L"at the top left", L"at the top centre", L"at the top right"},
		{L"on the left", L"in the centre", L"on the right"},
		{L"at the bottom left", L"at the bottom centre", L"at the bottom right"}};
	return places[row][col];
}

struct ControlLocation {
	const wchar_t* button = L"";
	const wchar_t* menu = L"";
	std::wstring path;
};

static ControlLocation LocateControl(uintptr_t item, int width, int height, const char* originalPalette)
{
	ControlLocation location;
	uintptr_t bar = 0;
	location.button = ControlPosition(item, width, height, &bar);
	if (!*location.button && bar) {
		const auto route = zbn::FindPaletteRoute(bar, item, originalPalette);
		if (route.tabItem) {
			location.menu = ControlPosition(route.tabItem, width, height);
			if (*location.menu) location.path = Widen(route.path.c_str());
		}
	}
	return location;
}

static ControlLocation CurrentControlLocation(const char* itemPath)
{
	if (!itemPath || !*itemPath) return {};
	if (!gZBrushWnd) EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&gZBrushWnd));
	RECT client = {};
	if (!gZBrushWnd || GetWindowThreadProcessId(gZBrushWnd, nullptr) != GetCurrentThreadId() ||
		IsIconic(gZBrushWnd) || !GetClientRect(gZBrushWnd, &client))
		return {};
	// The canonical command identifies the action even in a custom menu.
	const std::string palette(itemPath, strcspn(itemPath, ":"));
	return LocateControl(SafeHotkeyItem(itemPath), client.right, client.bottom, palette.c_str());
}

static std::wstring ControlTarget(const wchar_t* name, double binding, const ControlLocation& location)
{
	const std::wstring button = ControlLabel(name, binding);
	if (*location.button) return button + L" " + location.button;
	if (!location.path.empty()) {
		std::wstring path = location.path;
		const size_t next = path.find(L" > ");
		path.insert(next == std::wstring::npos ? path.size() : next, std::wstring(L" ") + location.menu);
		return path + L" > " + button;
	}
	return button;
}

static std::wstring OverlayWaitNotice(double binding, const ControlLocation& location)
{
	return L"Overlay is waiting for Edit.\nAfter drawing your model, choose " + ControlTarget(L"Edit", binding, location) + L".";
}

static std::wstring GuideEditHint(double binding, const ControlLocation& location)
{
	return L"Overlay needs " + ControlTarget(L"Edit", binding, location) + L".";
}

ZFUNC RSOverlayWait(char* text, double binding, char*, int, char*, int, char**)
{
	SetOverlayWaiting(true);
	if (text && strcmp(text, "notice") == 0)
		ShowStatus(Utf8(OverlayWaitNotice(binding, CurrentControlLocation("Transform:Edit"))).c_str(), 4000, false);
	return 1;
}

static std::wstring PerspectiveNotice(const char* result, double binding, const ControlLocation& location)
{
	std::wstring message = result ? Widen(result) : L"";
	if (!message.empty()) message += L"\n";
	return message + L"Perspective is on. To turn it off, choose " + ControlTarget(L"Persp", binding, location) + L".";
}

static bool SafePerspectivePath(char (&path)[256])
{
	__try {
		return zbn::PerspectivePath(path);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		path[0] = 0;
		return false;
	}
}

ZFUNC RSPerspectivePath(char*, double, char* memory, int size, char*, int, char**)
{
	if (!memory || size <= 0) return 0;
	memory[0] = 0;
	if (!gZBrushWnd) EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&gZBrushWnd));
	if (!gZBrushWnd || GetWindowThreadProcessId(gZBrushWnd, nullptr) != GetCurrentThreadId()) return 0;
	char resolved[256] = {};
	if (!SafePerspectivePath(resolved) || strlen(resolved) >= static_cast<size_t>(size)) return 0;
	strcpy_s(memory, static_cast<size_t>(size), resolved);
	return 1;
}

// Verified after ZScript applies ISet and redraws. Zero in either check
// means that no such operation has been attempted in the current session.
static int gPerspectiveSetCheck = 0, gPerspectiveRestoreCheck = 0;

ZFUNC RSVerifyPerspective(char* operation, double wanted, char*, int, char*, int, char**)
{
	const auto& state = zbn::S();
	const uintptr_t item = zbn::PerspectiveItem();
	uint8_t flags = 0;
	const bool ok = (wanted == 0 || wanted == 1) && ProjectionState() == wanted &&
		item && state.oItemFlags && zbn::Get(item + state.oItemFlags, flags) && (flags & 1) == wanted;
	const bool restoring = operation && strcmp(operation, "restore") == 0;
	(restoring ? gPerspectiveRestoreCheck : gPerspectiveSetCheck) = ok ? 1 : -1;
	if (!ok) ProjectLog(restoring ? "perspective: restoration not confirmed" : "perspective: requested state not confirmed", L"");
	return ok ? 1 : 0;
}

ZFUNC RSAutoFitStatus(char* text, double binding, char*, int, char*, int, char**)
{
	// ZScript sends the batch flag, control path and fit result. Split only
	// the first two separators so the result can contain ordinary punctuation.
	const char* input = text;
	const char* modeEnd = input ? strchr(input, '|') : nullptr;
	const char* pathEnd = modeEnd ? strchr(modeEnd + 1, '|') : nullptr;
	if (!pathEnd)
		return 0;
	const bool batch = *input == '1';
	const std::string path(modeEnd + 1, pathEnd);
	const char* result = pathEnd + 1;
	const bool perspective = ProjectionState() == 1;
	const double duration = batch ? 4000 : perspective ? 6000 : 3500;
	if (!perspective)
		return ShowStatus(result, duration, false);
	const std::wstring notice = PerspectiveNotice(result, binding, CurrentControlLocation(path.c_str()));
	return ShowStatus(Utf8(notice).c_str(), duration, false);
}

static std::wstring EditRequiredNotice(double binding)
{
	return L"Turn on " + ControlTarget(L"Edit", binding, CurrentControlLocation("Transform:Edit")) + L" first.";
}

ZFUNC RSEditRequired(char*, double binding, char*, int, char*, int, char**)
{
	return ShowStatus(Utf8(EditRequiredNotice(binding)).c_str(), 3500, false);
}

// Wait for two consecutive idle samples of the same project so a load,
// a pen stroke or a transient Edit change cannot start canvas setup.
static bool OverlayReady(bool idle, int edit, uint64_t project)
{
	const bool candidate = gOverlayWaiting && idle && edit == 1;
	const bool ready = candidate && gEditSeen && project == gEditProject;
	gEditSeen = candidate && !ready;
	gEditProject = project;
	return ready;
}

static uintptr_t SafeHotkeyItem(const char* path)
{
	__try {
		return zbn::HotkeyItem(path);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return 0;
	}
}

static bool SafeItemCanRun(uintptr_t item)
{
	__try {
		return zbn::ItemCanRun(item);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static void SafeRestorePointer(uintptr_t pointer, const zbn::PointerPosition& saved)
{
	__try {
		zbn::RestorePointer(pointer, saved);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

static bool SafeRunHotkey(const char* path)
{
	__try {
		return zbn::RunHotkey(path);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

using ScriptPointerFn = void(__fastcall*)(uintptr_t);
static ScriptPointerFn gOriginalScriptPointer = nullptr;
static thread_local bool tKeepModePointer = false;

static void __fastcall ScriptPointerHook(uintptr_t itemWindow)
{
	if (!tKeepModePointer)
		gOriginalScriptPointer(itemWindow);
}

// IPress provides the button's coordinates to its action independently
// of this helper. Preserve the native pointer through keyboard mode
// changes so a redraw inside the script still uses the real hover.
static bool InstallScriptPointerHook()
{
	if (gOriginalScriptPointer)
		return true;
	BYTE* const fn = reinterpret_cast<BYTE*>(zbn::S().scriptPointerFn);
	if (!zbn::CanHookScriptPointer(reinterpret_cast<uintptr_t>(fn)))
		return false;
	LONG64 original = 0;
	memcpy(&original, fn, sizeof original);
	BYTE* const page = NearPage(fn);
	if (!page)
		return false;

	BYTE* const relay = page + 32;
	memcpy(page, &original, sizeof original);
	PutJump(page + sizeof original, fn + sizeof original);
	PutJump(relay, reinterpret_cast<const void*>(&ScriptPointerHook));
	const int32_t offset = static_cast<int32_t>(reinterpret_cast<intptr_t>(relay) - reinterpret_cast<intptr_t>(fn + 5));
	BYTE jump[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
	memcpy(jump + 1, &offset, sizeof offset);
	LONG64 replacement = 0;
	memcpy(&replacement, jump, sizeof replacement);

	DWORD old = 0;
	if (!VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old) ||
		!VirtualProtect(fn, sizeof jump, PAGE_EXECUTE_READWRITE, &old)) {
		VirtualFree(page, 0, MEM_RELEASE);
		return false;
	}
	FlushInstructionCache(GetCurrentProcess(), page, 48);
	gOriginalScriptPointer = reinterpret_cast<ScriptPointerFn>(page);
	const bool installed = InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(fn), replacement, original) == original;
	DWORD unused;
	VirtualProtect(fn, sizeof jump, old, &unused);
	FlushInstructionCache(GetCurrentProcess(), fn, sizeof jump);
	if (!installed) {
		gOriginalScriptPointer = nullptr;
		VirtualFree(page, 0, MEM_RELEASE);
	}
	return installed;
}

static bool SafeEnableItem(const char* path, bool on)
{
	__try {
		return zbn::EnableItem(path, on);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static bool SafeKeysToText(int code)
{
	__try {
		return zbn::KeysToText(code);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return true;  // can't tell: the key is ZBrush's
	}
}

static bool JefHotkeyWindowActive()
{
	return !gAdjust && !gNativeModalActive && gJefKeyWnd && gJefKeyMain && GetForegroundWindow() == gJefKeyMain;
}

static constexpr LPARAM kJefLowLevelDispatch = 1, kJefQueueDispatch = 2;

static bool QueueJefHotkey(int row, LPARAM source = kJefLowLevelDispatch)
{
	return row >= 0 && OverlayAllowsKey(row) && SafeItemCanRun(gJefKeyItems[row].load()) &&
		PostMessageW(gJefKeyWnd, WM_RS_JEFKEY, static_cast<WPARAM>(row), source);
}

// The panel posts its clicks to ZBrush's thread.
static const UINT WM_RS_JEFPRESS = WM_APP + 47;
static const WPARAM kPressReferencePrevious = 9, kPressReferenceNext = 10, kPressNamedAdd = 11, kPressPanelFit = 12;
static const WPARAM kPressReopenLoadImages = 13;
static const WPARAM kPressMatchPoint = 14;
static const WPARAM kPressModeSync = 15;

// The DLL's mode changed without its button (a project opened), or PureRef
// has no image left: on ZBrush's thread, run the mode's button.
static void RequestModeSync()
{
	if (gJefKeyWnd)
		PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, kPressModeSync, 0);
}

// ZBrush made a document of its own, not one read from a project: as a
// project with no references opening. ZBrush's thread.
static const WPARAM kPressNewDocument = 16;
static void DocumentReplaced()
{
	EnsureLock();
	EnterCriticalSection(&gTrackLock);
	EnterCriticalSection(&gOverlayLock);
	gCurrentZpr.clear();
	++gZprOpenRevision;
	gBoardAskPending = false;
	LoadBoard();
	OpenAssociatedBoard(L"");
	SwitchProject(L"");
	LeaveCriticalSection(&gOverlayLock);
	LeaveCriticalSection(&gTrackLock);
	if (gOverlayWnd)
		PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
}

// Each of ZBrush's blits (its UI thread, the overlay on or off). ZBrush puts
// a new document object in g_ZDocument for Document > New (sub_1404BEAE0),
// Document > Open and Revert (sub_1404BE7A0), and when it reads a project
// (sub_140A51050). A project's comes while the .zpr is still open (its
// loader, sub_140A5ECD0, parses through the open file and closes it after),
// so at the blit the file is open or its read has completed (ZprDone: a new
// open revision) since the last blit. Every other new object is a new
// document.
static void NoteDocument()
{
	static uintptr_t lastDoc = 0;
	static uint64_t lastOpen = 0;
	const uintptr_t doc = zbn::Doc();
	const uint64_t open = gZprOpenRevision;
	if (doc && doc != lastDoc) {
		const bool project = gZprCount != 0 || open != lastOpen;
		if (lastDoc) {
			if (FILE* f = OpenLog()) {
				fprintf(f, "%lu document replaced (%p -> %p): %s\n", GetTickCount(), reinterpret_cast<void*>(lastDoc),
					reinterpret_cast<void*>(doc), project ? "a project read" : "a new document, as a project without references");
				fclose(f);
			}
			if (!project && gJefKeyWnd)
				PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, kPressNewDocument, 0);
		}
		lastDoc = doc;
	}
	lastOpen = open;
}

static bool FitPointMouse(WPARAM event)
{
	static bool swallowUp = false, runFit = false;
	if (event == WM_LBUTTONUP && swallowUp) {
		swallowUp = false;
		if (runFit && gJefKeyWnd)
			PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, kPressMatchPoint, 0);
		return true;
	}
	if (event != WM_LBUTTONDOWN || !gFitPointArmed || GetForegroundWindow() != gZBrushWnd)
		return false;
	POINT cursor;
	if (!GetCursorPos(&cursor) || GetAncestor(WindowFromPoint(cursor), GA_ROOT) != gZBrushWnd)
		return false;
	if (!TryEnterCriticalSection(&gOverlayLock)) {
		// Retrying a point is safer than passing the click to the brush.
		swallowUp = true;
		runFit = false;
		return true;
	}
	const OverlayState st = gOverlay;
	int panelX = 0, panelY = 0, panelW = 0, panelH = 0;
	if (gMode == 1) PanelRect(gKeyLiveW, gKeyLiveH, panelX, panelY, panelW, panelH);
	const double overlayX = cursor.x - st.screenX, overlayY = cursor.y - st.screenY;
	const bool inPanel = panelW > 0 && panelH > 0 && overlayX >= panelX && overlayX < panelX + panelW &&
		overlayY >= panelY && overlayY < panelY + panelH;
	const bool onCanvas = gFitPointArmed && st.visible && gMode != 2 && st.pixelsPerDoc > 0 &&
		!inPanel && CursorOverOverlay(cursor, st) && CanvasAt(cursor);
	if (!onCanvas) {
		LeaveCriticalSection(&gOverlayLock);
		return false;
	}
	const int slot = gFitPoint.slot;
	const bool referenceValid = gFitPoint.project == gReferenceProjectRevision && ReferenceCount(slot) && ActiveMaskId(slot) == gFitPoint.id;
	if (referenceValid && !AtView(CurrentRotCodes(), slot)) {
		LeaveCriticalSection(&gOverlayLock);
		return false;
	}
	swallowUp = true;
	runFit = false;
	if (!referenceValid) gFitPointArmed = false;
	const char* notice = !referenceValid ? "~The selected reference changed. Open Match Point again." :
		"~Click a visible part of the sculpt in the selected reference view.";
	if (referenceValid && gViews[slot].scale > 0) {
		const double docX = (cursor.x - st.screenX) / st.pixelsPerDoc, docY = (cursor.y - st.screenY) / st.pixelsPerDoc;
		const int x = static_cast<int>(docX), y = static_cast<int>(docY);
		const auto depth = ReadNativeDepth();
		float value = 0;
		double pos[3], sc[3], rotation[9];
		if (depth.ok && x >= 0 && y >= 0 && x < depth.w && y < depth.h &&
			ReadOwn(depth.base + y * depth.pitch + x * depth.stride, &value, sizeof value) &&
			std::isfinite(value) && fabs(value) < 1e6 && !DepthSame(value, depth.bg) && zbn::Camera(pos, sc, rotation) && sc[0] > 0) {
			Cam camera{};
			camera.r = sc[0] / gViews[slot].scale;
			camera.invD = ProjInvD(st.docW, st.docH, camera.r);
			camera.pivot = pos[2] - (camera.invD > 0 ? 2 * camera.r / camera.invD : 0);
			const double perspective = 1 - DepthZ(camera, value) * camera.invD;
			const double centreX = st.docW * .5, centreY = st.docH * .5;
			if (std::isfinite(perspective) && perspective > 0.05) {
				gFitPoint.modelX = ((docX - centreX) * perspective - (pos[0] - centreX)) / camera.r;
				gFitPoint.modelY = ((docY - centreY) * perspective - (pos[1] - centreY)) / camera.r;
				gFitPoint.ready = runFit = true;
				gFitPointArmed = false;
			}
		}
	}
	LeaveCriticalSection(&gOverlayLock);
	if (!runFit) {
		std::string message(notice);
		RSStatus(message.data(), 0, nullptr, 0, nullptr, 0, nullptr);
	}
	return true;
}

static void ReopenLoadImages()
{
	if (gJefKeyWnd)
		PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, kPressReopenLoadImages, 0);
}
static const char* const kScaleItems[2] = {"JEF:PureRef:Smaller", "JEF:PureRef:Larger"};

static void RunPanelAdd(int slot)
{
	if (slot < 0 || gPanelAddSlot >= 0)
		return;
	gPanelAddSlot = slot;
	SafeRunHotkey("JEF:Load References");
	gPanelAddSlot = -1;
}

static void AssignPanelView(int place, int slot)
{
	char command[12];
	sprintf_s(command, "%c %d", place == 0 ? 'a' : 'b', slot < 0 ? -5 : slot);
	RSDisplay(command, 0, nullptr, 0, nullptr, 0, nullptr);
}

// The hook owns the button pair. Only the UI thread redraws or saves,
// and at most one move is queued even with a high-rate tablet.
static constexpr UINT WM_RS_PANELRESIZE = WM_APP + 48;
static bool gPanelButtonHeld = false;  // mouse hook thread only
static std::atomic<bool> gPanelMoveQueued{false};
struct PanelResize {
	int startX, width, canvas, side;
	uint64_t project;
};
static PanelResize gPanelResize = {};  // guarded by gOverlayLock

static bool PanelResizeMouse(WPARAM event)
{
	if (!gPanelButtonHeld) return false;
	if (event == WM_MOUSEMOVE && !gPanelMoveQueued.exchange(true)) {
		if (!PostMessageW(gJefKeyWnd, WM_RS_PANELRESIZE, 0, 0)) gPanelMoveQueued = false;
	}
	if (event != WM_LBUTTONUP) return false;
	gPanelButtonHeld = false;
	POINT pt;
	const bool have = GetCursorPos(&pt) != 0;
	if (!PostMessageW(gJefKeyWnd, WM_RS_PANELRESIZE, have ? 1 : 2, have ? pt.x : 0))
		gPanelPreview = 0;
	return true;
}

// Use the same logical pixels as the drawing code, including on scaled
// monitors and where the canvas extends beyond a panned document.
static bool PanelResizeHit(POINT pt, PanelResize& drag)
{
	const auto& st = gOverlay;
	if (gMode != 1 || !st.visible || st.pixelsPerDoc <= 0 || gNativeModalActive || gFileDialog ||
		gAdjust || gFitPointArmed || ReferenceFitActive()) return false;
	int px, py, pw, ph;
	const int canvas = PanelRect(static_cast<int>(st.docW * st.pixelsPerDoc + 0.5),
		static_cast<int>(st.docH * st.pixelsPerDoc + 0.5), px, py, pw, ph);
	if (canvas <= 0 || !InRect(PanelEdge(px, py, pw, ph), pt.x - st.screenX, pt.y - st.screenY) || !CanvasAt(pt))
		return false;
	drag = {pt.x, pw, canvas, gPanelLeft, gReferenceProjectRevision.load()};
	return true;
}

static int DragPanelWidth(const PanelResize& drag, int cursorX)
{
	const int delta = (cursorX - drag.startX) * (drag.side ? 1 : -1);
	if (!delta) return gPureRefWidth.load();
	const int wanted = std::clamp(drag.width + delta, 0, drag.canvas);
	const int pixels = PanelWidth(drag.canvas, static_cast<int>(std::lround(10000.0 * wanted / drag.canvas)));
	return std::clamp(static_cast<int>(std::lround(10000.0 * pixels / drag.canvas)), 1, kMaxPanelWidth);
}

// Caller holds the overlay lock. Discard a preview if the user switches
// projects, modes or sides before releasing the button.
static bool UpdatePanelResize(int cursorX, bool finish, bool cancel)
{
	const auto& drag = gPanelResize;
	if (!gPanelPreview.load()) return false;
	if (cancel || !gOverlay.visible || gMode != 1 || gPanelLeft != drag.side ||
		gReferenceProjectRevision != drag.project || gNativeModalActive || gFileDialog) {
		gPanelPreview = 0;
	} else {
		const int width = DragPanelWidth(drag, cursorX);
		if (!finish && width == gPanelPreview.load()) return false;
		if (finish) {
			gPanelPreview = 0;
			if (width != gPureRefWidth.load()) {
				gPureRefWidth = width;
				SaveDisplay();
			}
		} else gPanelPreview = width;
	}
	gRedrawPending = true;
	return true;
}

static LRESULT CALLBACK JefKeyProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_RS_PANELRESIZE) {
		if (!wp) gPanelMoveQueued = false;
		POINT pt = {};
		const bool cancel = wp == 2 || GetForegroundWindow() != gZBrushWnd || (!wp && !GetCursorPos(&pt));
		EnterCriticalSection(&gOverlayLock);
		const bool changed = UpdatePanelResize(wp ? static_cast<int>(lp) : pt.x, wp != 0, cancel);
		LeaveCriticalSection(&gOverlayLock);
		if (changed) InvalidateCanvas(kRepaintAsked);
		return 0;
	}
	if (msg == WM_TIMER && wp == kOverlayWaitTimer) {
		static bool starting = false;
		if (!gOverlayWaiting || starting) return 0;
		const bool idle = gJefKeyMain && GetForegroundWindow() == gJefKeyMain && !Dragging() &&
			!gNativeModalActive && !gFileDialog && !ZBrushDialogUp();
		const int edit = idle ? CompatEditMode() : -1;
		const uintptr_t overlay = idle && edit == 1 ? SafeHotkeyItem(kHotkeyItems[0]) : 0;
		if (idle) {
			// About two seconds of failed reads: stop waiting and say why.
			const bool unavailable = edit < 0 || (edit == 1 && !overlay);
			gOverlayUnavailableSamples = unavailable ? gOverlayUnavailableSamples + 1 : 0;
			if (gOverlayUnavailableSamples >= 16) {
				SetOverlayWaiting(false);
				ShowStatus(edit < 0 ? "~Jef: Overlay could not read ZBrush's Edit switch." :
					"~Jef: Overlay could not find its ZBrush command.", 5000, false);
				return 0;
			}
		}
		if (OverlayReady(idle, edit, gReferenceProjectRevision.load()) && overlay && SafeItemCanRun(overlay)) {
			// Use the normal switch path, which rechecks Transform:Edit before
			// touching the canvas and clears the request even if startup fails.
			starting = true;
			JefKeyProc(wnd, WM_RS_JEFKEY, 0, kOverlayReadyDispatch);
			starting = false;
		}
		return 0;
	}
	if ((msg == WM_RS_JEFPRESS || msg == WM_RS_JEFKEY) && gNativeModalActive)
		return 0;
	if (gOverlayWaiting && (msg == WM_RS_JEFPRESS || (msg == WM_RS_JEFKEY && wp >= 2)))
		return 0;
	if (msg == WM_RS_JEFPRESS && wp == kPressMatchPoint) {
		EnterCriticalSection(&gOverlayLock);
		const int slot = gFitPoint.slot, mode = gMode;
		const bool valid = gFitPoint.ready && gFitPoint.project == gReferenceProjectRevision && ReferenceCount(slot) &&
			ActiveMaskId(slot) == gFitPoint.id && AtView(CurrentRotCodes(), slot);
		if (valid) gPanelBlank[slot] = false;
		LeaveCriticalSection(&gOverlayLock);
		if (valid && mode == 1)
			JefKeyProc(wnd, WM_RS_JEFPRESS, kPressPanelFit, slot);
		else if (valid && mode == 0) {
			char now[] = "go";
			RSViewNow(now, 0, nullptr, 0, nullptr, 0, nullptr);
			SafeRunHotkey("JEF:Auto Fit to Model");
		}
		EnterCriticalSection(&gOverlayLock);
		gFitPoint = {};
		LeaveCriticalSection(&gOverlayLock);
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && (wp == kPressReferencePrevious || wp == kPressReferenceNext)) {
		StepPanelReference(static_cast<int>(lp), wp == kPressReferenceNext ? 1 : -1);
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp == kPressNamedAdd) {
		const int slot = static_cast<int>(lp);
		EnterCriticalSection(&gOverlayLock);
		const bool valid = gMode == 1 && gPanelAddSlot < 0 && ViewHasImage(slot) && gPanelBlank[slot] &&
			ReferenceCount(slot) < kReferencesPerView;
		LeaveCriticalSection(&gOverlayLock);
		if (valid)
			RunPanelAdd(slot);
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp == kPressPanelFit) {
		const int slot = static_cast<int>(lp);
		EnterCriticalSection(&gOverlayLock);
		if (gMode != 1 || gPanelFitSlot >= 0 || !ViewHasImage(slot) || gPanelBlank[slot]) {
			LeaveCriticalSection(&gOverlayLock);
			return 0;
		}
		const int previous = gActiveView, last = gLastSnapped;
		const bool classicPersp = gPerspFor[0], panelPersp = gPerspFor[1];
		// In Classic the fitter can sample the entire model without the
		// panel covering part of it. Keep the saved mode as PureRef.
		gPanelFitSlot = slot;
		gPanelFitRequested = true;
		gMode = 0;
		gRedrawPending = true;
		LeaveCriticalSection(&gOverlayLock);
		const bool ran = SafeRunHotkey("JEF:Load References");
		EnterCriticalSection(&gOverlayLock);
		gPanelFitRequested = false;
		gMode = 1;
		const std::vector<int> codes = CurrentRotCodes();
		SetCameraSnapped(SnappedViewSlot(codes) >= 0);
		if (codes.empty() && ViewHasImage(previous)) {
			gCameraView = -1;
			ShowViewAway(previous);
		} else
			ViewTickCodes(codes);
		gPanelFitSlot = -1;
		gLastSnapped = last;
		gPerspFor[0] = classicPersp;
		gPerspFor[1] = panelPersp;
		SaveDisplay();
		gShownSet = false;
		gRedrawPending = true;
		LeaveCriticalSection(&gOverlayLock);
		RedrawReferences();
		if (gLoadImagesDeferred) {
			gLoadImagesDeferred = false;
			ReopenLoadImages();
		}
		ProjectLog(ran ? "panel Auto Fit: script returned" : "panel Auto Fit: script item unavailable", L"");
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && (wp == 2 || wp == 3) && !gMulti) {
		// Multiview off: step the one image to the next view with an image,
		// then the empty add slot, as a Multiview cell steps.
		EnterCriticalSection(&gOverlayLock);
		LoadViews();
		const int shown = PanelSingleSlot();
		gSinglePick = StepViewWithImage(shown, -1, wp == 3 ? 1 : -1);
		if (gSinglePick >= 0)
			gPanelBlank[gSinglePick] = false;
		gRedrawPending = true;
		if (FILE* f = OpenLog()) {
			fprintf(f, "%lu panel arrow %s: view %d -> %d\n", GetTickCount(), wp == 3 ? "right" : "left", shown, gSinglePick);
			fclose(f);
		}
		LeaveCriticalSection(&gOverlayLock);
		if (gOverlayWnd)
			PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp >= 2 && wp <= 5) {
		char command[] = "a -3";
		command[0] = wp < 4 ? 'a' : 'b';
		command[3] = wp % 2 ? '4' : '3';
		RSDisplay(command, 0, nullptr, 0, nullptr, 0, nullptr);
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp == 6) {
		// No model in Edit: no camera, so no snapped view to add to. Load
		// Images instead, where the view is picked (it adds on the stand-in
		// camera then).
		EnterCriticalSection(&gOverlayLock);
		const bool noModel = gOverlay.visible && !gCamOk;
		LeaveCriticalSection(&gOverlayLock);
		if (noModel) {
			ProjectLog("panel add with no model in Edit: Load References opened", L"");
			SafeRunHotkey("JEF:Load References");
			return 0;
		}
		const int place = static_cast<int>(lp);
		EnterCriticalSection(&gOverlayLock);
		LoadViews();
		const int snapped = SnappedViewSlot(CurrentRotCodes());
		const int loadsBefore = snapped >= 0 ? gViewLoads[snapped] : 0;
		const int clicked = place == 0 ? gMultiA : place == 1 ? gMultiB : -1;
		const int other = place == 0 ? gMultiB : place == 1 ? gMultiA : -1;
		LeaveCriticalSection(&gOverlayLock);
		RunPanelAdd(snapped);
		EnterCriticalSection(&gOverlayLock);
		const bool loaded = snapped >= 0 && ViewHasImage(snapped) && gViewLoads[snapped] != loadsBefore;
		LeaveCriticalSection(&gOverlayLock);
		if (loaded && place >= 0) {
			if (other == snapped && clicked != snapped)
				AssignPanelView(1 - place, clicked);
			AssignPanelView(place, snapped);
		}
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp == 7 && lp >= 0 && lp < kDefaultView) {
		RemoveReference(static_cast<int>(lp));
		EnterCriticalSection(&gOverlayLock);
		const bool any = AnyViewHasImage();
		LeaveCriticalSection(&gOverlayLock);
		SafeEnableItem("JEF:PureRef Mode", any);
		if (!any)
			RequestModeSync();
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp == kPressModeSync) {
		EnterCriticalSection(&gOverlayLock);
		const int mode = gMode;
		const bool empty = !AnyViewHasImage();
		LeaveCriticalSection(&gOverlayLock);
		// The button's own script, so the switches and Auto Persp follow.
		// Hidden while the overlay is off, it may not run: then the mode
		// alone, which the menu shows when it next refreshes.
		const bool classic = mode == 0 || (mode == 1 && empty);
		const char* item = classic ? "JEF:Classic Mode" : mode == 1 ? "JEF:PureRef Mode" : "JEF:Board Mode";
		const bool pressed = SafeRunHotkey(item);
		if (!pressed && classic && mode != 0) {
			char command[] = "mode 0";
			RSDisplay(command, 0, nullptr, 0, nullptr, 0, nullptr);
		}
		if (FILE* f = OpenLog()) {
			fprintf(f, "%lu mode sync: mode %d%s, %s %s\n", GetTickCount(), mode, mode == 1 && empty ? " with no image" : "",
				item, pressed ? "pressed" : "could not be pressed");
			fclose(f);
		}
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp == kPressNewDocument) {
		DocumentReplaced();
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp == kPressReopenLoadImages) {
		SafeRunHotkey("JEF:Load References");
		return 0;
	}
	if (msg == WM_RS_JEFPRESS && wp < 2) {
		SafeRunHotkey(kScaleItems[wp]);
		return 0;
	}
	if (msg == WM_RS_JEFKEY && wp == kAddCurrentHotkey)
		return JefKeyProc(wnd, WM_RS_JEFPRESS, 6, -1);
	if (msg == WM_RS_JEFKEY && wp < static_cast<WPARAM>(kHotkeyCount)) {
		const char* item = kHotkeyItems[wp];
		const bool modeKey = lp == kOverlayReadyDispatch || ((lp == kJefLowLevelDispatch || lp == kJefQueueDispatch) &&
			(wp == kBoardSwitchHotkey || wp == kBoardWideHotkey));
		POINT screen = {};
		const HWND focus = modeKey ? GetForegroundWindow() : nullptr;
		zbn::PointerPosition saved;
		const uintptr_t pointer = focus && !Dragging() && GetCursorPos(&screen) ? zbn::ReadPointer(saved) : 0;
		const bool keepPointer = tKeepModePointer;
		if (pointer && !keepPointer)
			tKeepModePointer = InstallScriptPointerHook();
		const bool ran = SafeRunHotkey(item);
		tKeepModePointer = keepPointer;
		POINT after = {};
		if (pointer && GetForegroundWindow() == focus && !Dragging() && GetCursorPos(&after) &&
			after.x == screen.x && after.y == screen.y)
			SafeRestorePointer(pointer, saved);
		char line[160];
		const char* source = lp == kJefLowLevelDispatch ? " (low-level keyboard hook)" :
			lp == kJefQueueDispatch ? " (keyboard message queue)" : lp == kOverlayReadyDispatch ? " (Edit ready)" : "";
		sprintf_s(line, "hotkey for %s: %s%s", item, ran ? "run" : "not found", source);
		ProjectLog(line, L"");
		return 0;
	}
	if (msg == WM_TIMER) {
		PerfScope p(kPerfHotkeyItems);
		for (int i = 0; i < kHotkeyCount; ++i)
			gJefKeyItems[i].store(SafeHotkeyItem(kHotkeyItems[i]));
		if (gOverlay.visible && !gImageAdjustItems[0])
			for (size_t i = 0; i < std::size(gImageAdjustItems); ++i)
				gImageAdjustItems[i] = SafeHotkeyItem(kImageAdjustPaths[i]);
		RefreshJefHotkeySettings();
		RefreshJefProjectHotkeys();
		if (!gNativeModalActive && !gFileDialog) ApplyProjectMatches();
		jefstore::StorageTick(gNativeModalActive || gFileDialog);
		return 0;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

// A left click on PureRef's Multiview button (mouse hook, gOverlayLock
// held): JEF > Multiview's switch pressed on ZBrush's thread, as its hotkey
// does (the script then turns Multiview on or off and redraws). ZBrush sees
// neither the click's down nor its up. Where ZBrush has something over the
// button (a menu), the click stays ZBrush's.
static bool MultiButtonMouse(WPARAM wp, POINT hookPt)
{
	const OverlayState& st = gOverlay;
	if (wp != WM_LBUTTONDOWN || gMode != 1 || !st.visible || st.pixelsPerDoc <= 0 || !gJefKeyWnd || !ZBrushInFront())
		return false;
	// The cursor as ZBrush's window sees it: the hook's point is in physical
	// screen pixels, 1.5 times further out on a display scaled 150% (build
	// 350-354 missed the button there and ZBrush took the click).
	(void)hookPt;
	POINT pt;
	if (!GetCursorPos(&pt) || GetAncestor(WindowFromPoint(pt), GA_ROOT) != gZBrushWnd)
		return false;
	const int ow = static_cast<int>(st.docW * st.pixelsPerDoc + 0.5), oh = static_cast<int>(st.docH * st.pixelsPerDoc + 0.5);
	int px, py, pw, ph, x0, y0, x1, y1;
	PanelRect(ow, oh, px, py, pw, ph);
	if (!gPanelPreview.load() && PanelResizeHit(pt, gPanelResize)) {
		gPanelButtonHeld = true;
		gPanelPreview = gPureRefWidth.load();
		gRedrawPending = true;
		return true;
	}
	// The buttons show only with the cursor on the panel: otherwise the
	// click is ZBrush's.
	if (!PanelHover(ow, oh, st))
		return false;
	const double mx = pt.x - st.screenX, my = pt.y - st.screenY;
	// The side arrows cycle the cell's view (Multiview off: the one image's);
	// greyed (no view has an image), the click goes nowhere.
	for (int cell = 0; cell < ArrowCells(); ++cell)
		for (int side = 0; side < 2; ++side) {
			ArrowRect(px, py, pw, ph, cell, side, x0, y0, x1, y1);
			if (mx >= x0 && my >= y0 && mx < x1 && my < y1 && CanvasAt(pt)) {
				if (AnyViewHasImage())
					PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, static_cast<WPARAM>(2 + cell * 2 + side), 0);
				gMultiButtonEatUp = true;
				return true;
			}
		}
	const PanelToolbar bar = PureRefToolbar(px, py, pw, ph);
	PanelPlace places[2];
	const int count = PureRefPlaces(px, py, pw, ph, places);
	for (int i = 0; i < count; ++i) {
		const PanelPlace& place = places[i];
		RECT arrows[2];
		if ((place.image || place.namedBlank) && ReferenceArrows(place.rect, bar.bounds, arrows))
			for (int side = 0; side < 2; ++side)
				if (InRect(arrows[side], mx, my) && CanvasAt(pt)) {
					if (ReferenceCount(place.slot) > 0)
						PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, side ? kPressReferenceNext : kPressReferencePrevious, place.slot);
					gMultiButtonEatUp = true;
					return true;
				}
		if (place.image) {
			const auto header = HeaderRects(place);
			if ((InRect(header.fit, mx, my) || InRect(header.trash, mx, my)) && CanvasAt(pt)) {
				PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, InRect(header.fit, mx, my) ? kPressPanelFit : 7, place.slot);
				gMultiButtonEatUp = true;
				return true;
			}
		} else {
			AddButtonRect(place.rect, x0, y0, x1, y1);
			if (InRect({x0, y0, x1, y1}, mx, my) && CanvasAt(pt)) {
				if (place.namedBlank)
					PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, kPressNamedAdd, place.slot);
				else
					PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, 6, gMulti ? i : -1);
				gMultiButtonEatUp = true;
				return true;
			}
		}
	}
	if (!CanvasAt(pt))
		return false;
	const auto over = [&](PanelControl control) {
		const RECT& r = bar.buttons[control];
		return mx >= r.left && my >= r.top && mx < r.right && my < r.bottom;
	};
	if (over(kPanelMinus) || over(kPanelPlus)) {
		if (AnyViewHasImage())
			PostMessageW(gJefKeyWnd, WM_RS_JEFPRESS, over(kPanelPlus) ? 1 : 0, 0);
		gMultiButtonEatUp = true;
		return true;
	}
	if (!over(kPanelMulti))
		return false;
	for (int i = 0; i < kHotkeyCount; ++i)
		if (strcmp(kHotkeyItems[i], "JEF:PureRef:Multiview") == 0) {
			PostMessageW(gJefKeyWnd, WM_RS_JEFKEY, static_cast<WPARAM>(i), 0);
			gMultiButtonEatUp = true;
			return true;
		}
	return false;
}

static DWORD WINAPI KeyHookThread(LPVOID)
{
	InstallKeyboardHook();
	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0)
		DispatchMessageW(&msg);
	return 0;
}

// If the low-level hook lets a key through, ZBrush's queue can still
// dispatch a configured single-key binding. A successful low-level dispatch
// eats its input before Windows queues it. Replayed chord prefixes go to ZBrush.
static LRESULT CALLBACK JefHotkeyMessage(int code, WPARAM wp, LPARAM lp)
{
	static bool held[256] = {};
	if (code == HC_ACTION && wp == PM_REMOVE && static_cast<ULONG_PTR>(GetMessageExtraInfo()) != kJefNativeKey) {
		MSG& msg = *reinterpret_cast<MSG*>(lp);
		if (msg.message == WM_MOUSEMOVE && gOverlayLockReady && gMode == 1 && gZBrushWnd &&
			GetAncestor(msg.hwnd, GA_ROOT) == gZBrushWnd && TryEnterCriticalSection(&gOverlayLock)) {
			PanelResize hit = {};
			const bool resize = gPanelPreview.load() || (!Dragging() && PanelResizeHit(msg.pt, hit));
			LeaveCriticalSection(&gOverlayLock);
			if (resize) SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32644)));  // IDC_SIZEWE
		}
		if (msg.wParam < std::size(held)) {
			const UINT vk = static_cast<UINT>(msg.wParam);
			const bool down = msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN;
			const bool up = msg.message == WM_KEYUP || msg.message == WM_SYSKEYUP;
			if (up && held[vk]) {
				held[vk] = false;
				msg.message = WM_NULL;
			} else if (down && (msg.lParam & (1L << 30))) {
				if (held[vk])
					msg.message = WM_NULL;
			} else if (down) {
				held[vk] = false;
				if (JefHotkeyWindowActive()) {
					const int ch = HotkeyChar(vk);
					const int mods = (GetKeyState(VK_SHIFT) < 0 ? 256 : 0) | (GetKeyState(VK_CONTROL) < 0 ? 512 : 0) |
						(GetKeyState(VK_MENU) < 0 ? 1024 : 0);
					const int binding = ch | mods;
					if (ch && !SafeKeysToText(binding) && QueueJefHotkey(JefHotkeyRow(binding), kJefQueueDispatch)) {
						held[vk] = true;
						msg.message = WM_NULL;
					}
				}
			}
		}
	}
	return CallNextHookEx(nullptr, code, wp, lp);
}

static void JefKeyInstall()
{
	if (gJefKeyWnd)
		return;
	HINSTANCE inst = reinterpret_cast<HINSTANCE>(&__ImageBase);
	WNDCLASSW wc = {};
	wc.lpfnWndProc = JefKeyProc;
	wc.hInstance = inst;
	wc.lpszClassName = L"JefKeys";
	RegisterClassW(&wc);
	HWND main = nullptr;
	EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&main));
	gJefKeyMain = main;
	gJefKeyWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
	if (gJefKeyWnd) {
		JefKeyProc(gJefKeyWnd, WM_TIMER, 1, 0);
		SetTimer(gJefKeyWnd, 1, 1000, nullptr);
		if (gOverlayWaiting) SetOverlayWaiting(true);
	}
	if (gJefKeyWnd && gJefKeyMain && !SetWindowsHookExW(WH_GETMESSAGE, JefHotkeyMessage, nullptr, GetCurrentThreadId()))
		ProjectLog("hotkeys: could not install Jef's keyboard message hook", L"");
	// The key hook from now on, not only once the overlay is on.
	if (gJefKeyWnd && gJefKeyMain && InterlockedExchange(&gKeyHookOwned, 1) == 0) {
		if (const HANDLE thread = CreateThread(nullptr, 0, KeyHookThread, nullptr, 0, nullptr)) {
			CloseHandle(thread);
		} else {
			InterlockedExchange(&gKeyHookOwned, 0);
			ProjectLog("hotkeys: could not start the low-level keyboard thread", L"");
		}
	}
	ProjectLog(gJefKeyWnd && gJefKeyMain ? "hotkeys: Jef's hotkeys taken by its key hook (held Shift, Ctrl and Alt, two-key hotkeys, not while typing)"
		: "hotkeys: Jef's hotkeys left to ZBrush (its window not found)", L"");
}

static void SendKey(DWORD vk, bool down)
{
	INPUT in = {};
	in.type = INPUT_KEYBOARD;
	in.ki.wVk = static_cast<WORD>(vk);
	in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
	in.ki.dwExtraInfo = kJefNativeKey;
	SendInput(1, &in, sizeof in);
}

static bool JefKeyHook(DWORD vk, bool down)
{
	static bool held[256] = {};
	static DWORD first = 0;
	static int firstCode = 0;
	static bool firstUsed = false;
	if (vk >= std::size(held))
		return false;

	auto finishFirst = [&](bool released) {
		const DWORD key = first;
		first = 0;
		if (firstUsed || !JefHotkeyWindowActive() || SafeKeysToText(firstCode))
			return;
		if (QueueJefHotkey(JefHotkeyRow(firstCode))) {
			held[key] = !released;
		} else {
			SendKey(key, true);
			if (released)
				SendKey(key, false);
		}
	};

	if (!down) {
		if (held[vk]) {
			held[vk] = false;
			return true;
		}
		if (first && vk == first) {
			finishFirst(true);
			return true;
		}
		return false;
	}
	if (held[vk] || (first && vk == first))
		return true;
	if (vk == VK_ESCAPE && GetForegroundWindow() == gZBrushWnd && gFitPointArmed.exchange(false)) {
		held[vk] = true;
		char cancelled[] = "~Match Point cancelled.";
		RSStatus(cancelled, 0, nullptr, 0, nullptr, 0, nullptr);
		return true;
	}
	if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_LWIN || vk == VK_RWIN)
		return false;

	const int ch = HotkeyChar(vk);
	const int mods = ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 256 : 0) | ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 512 : 0) |
		((GetAsyncKeyState(VK_MENU) & 0x8000) ? 1024 : 0);
	const int binding = ch | mods;
	if (!ch || !JefHotkeyWindowActive() || SafeKeysToText(binding)) {
		if (first && !firstUsed)
			finishFirst(false);
		return false;
	}

	if (first) {
		const int chord = ((firstCode & 255) << 16) | binding;
		if (QueueJefHotkey(JefHotkeyRow(chord))) {
			held[vk] = true;
			firstUsed = true;
			return true;
		}
		if (!firstUsed)
			finishFirst(false);
	}
	// A key can be both a standalone shortcut and the start of a chord.
	// Wait for the second key before deciding which action to run.
	if (!first && JefChordStarts(binding)) {
		first = vk;
		firstCode = binding;
		firstUsed = false;
		return true;
	}
	if (QueueJefHotkey(JefHotkeyRow(binding))) {
		held[vk] = true;
		return true;
	}
	return false;
}

static void HotkeySave()
{
	if (jefstore::WriteFileSafe(HotkeyFile(), [](FILE* f) {
		for (int i = 0; i < kHotkeyCount; ++i)
			fprintf(f, "%d%s", gHk.code[i], i + 1 < kHotkeyCount ? " " : "\n");
	}))
		RefreshJefHotkeySettings();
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
static RECT HkCompatRect() { return HkRect(150, HkBottom() + 42, 170, 30); }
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
	HkText(dc, L"Data folder  " + jefstore::Home(), HkRect(20, 64, kHkW - 40, 18), gHk.small, dim, left | DT_PATH_ELLIPSIS);

	HkFill(dc, HkRect(20, 90, kHkW - 40, 1), panel);
	HkText(dc, L"Hotkeys", HkRect(20, 92, 200, 20), gHk.bold, text, left);
	HkText(dc, L"Click one to change it", HkRect(kHkW - 220, 92, 200, 20), gHk.small, dim, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

	for (int i = 0; i < kHotkeyCount; ++i) {
		const int y = kHkRow0 + i * kHkRowH;
		if (i % 2)
			HkFill(dc, HkRect(20, y, kHkW - 40, kHkRowH), RGB(43, 43, 43));
		// A key ZBrush also uses: its item under the name, the key framed red.
		const bool taken = !gHk.taken[i].empty();
		if (taken) {
			HkText(dc, kHotkeyNames[i], HkRect(30, y + 1, 230, 17), gHk.font, text, left);
			HkText(dc, L"Taken: " + gHk.taken[i], HkRect(30, y + 17, 232, 14), gHk.small, red, left | DT_END_ELLIPSIS);
		} else {
			HkText(dc, kHotkeyNames[i], HkRect(30, y, 230, kHkRowH), gHk.font, text, left);
		}
		const RECT k = HkKeyRect(i);
		const bool active = gHk.capture == i, hot = gHk.hover == i && gHk.capture < 0;
		HkFill(dc, k, active ? RGB(70, 50, 25) : hot ? RGB(58, 58, 58) : keyBg);
		HkFrame(dc, k, active || hot ? orange : taken ? red : RGB(70, 70, 70));
		HkText(dc, active ? L"Press keys\x2026" : HotkeyText(gHk.code[i]), k, gHk.font, taken && !active ? red : gHk.code[i] > 0 || active ? text : dim, centre);
	}

	int takenRows = 0;
	for (const std::wstring& t : gHk.taken)
		takenRows += !t.empty();
	const std::wstring hint = takenRows ? L"Keys in red are also ZBrush's own hotkeys (shown under the name): ZBrush's may win. Click one to change it."
		: L"Avoid keys ZBrush already uses: ZBrush's own hotkey may win.";
	HkText(dc, gHk.note.empty() ? hint : gHk.note, HkRect(20, HkBottom() + 6, kHkW - 40, 30), gHk.small, gHk.note.empty() ? (takenRows ? red : dim) : orange,
		DT_LEFT | DT_WORDBREAK);
	const RECT d = HkDefaultsRect(), c = HkCloseRect();
	HkFill(dc, d, gHk.hover == 100 ? RGB(66, 66, 66) : panel);
	HkFrame(dc, d, RGB(80, 80, 80));
	HkText(dc, L"Defaults", d, gHk.font, text, centre);
	const RECT k = HkCompatRect();
	HkFill(dc, k, gHk.hover == 102 ? RGB(66, 66, 66) : panel);
	HkFrame(dc, k, RGB(80, 80, 80));
	HkText(dc, L"Compatibility Check", k, gHk.font, text, centre);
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
		HkText(dc, L"Ctrl, Alt, Shift with a key, or hold one key and press another", HkRect(px, py + 110, 380, 20), gHk.small, dim, centre);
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
	if (r = HkCompatRect(), PtInRect(&r, p))
		return 102;
	return -1;
}

// The dialog can receive a new row click while the first key is still down.
static bool HkKeyDown(UINT vk)
{
	return vk && (GetKeyState(static_cast<int>(vk)) < 0 || (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000));
}

static void HkStartCapture(int row)
{
	gHk.capture = row;
	gHk.pending = -1;
	gHk.pendingVk = 0;
	gHk.error.clear();
	if (HkKeyDown(gHk.heldVk))
		return;

	gHk.heldVk = 0;
	// The prefix may have been held before the dialog got focus. Only
	// infer one when exactly one eligible key is already down.
	for (UINT vk = 1; vk < 256; ++vk) {
		if (vk == gHk.lastKeyVk || !HkKeyDown(vk) || !HotkeyChar(vk))
			continue;
		if (gHk.heldVk) {
			gHk.heldVk = 0;
			break;
		}
		gHk.heldVk = vk;
	}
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
	gHk.lastKeyVk = gHk.pendingVk;
	// A key that ended a modifier shortcut is a suffix. The held Shift,
	// Ctrl or Alt supplies the next row's prefix.
	if (gHk.heldVk == gHk.lastKeyVk && (code & 0x700))
		gHk.heldVk = 0;
	HkCheckTaken();
	if (!gHk.taken[row].empty())
		gHk.note = (gHk.note.empty() ? L"" : gHk.note + L" ") + HotkeyText(code) + L" is also ZBrush's hotkey for " + gHk.taken[row] + L": ZBrush's may win.";
}

static void HkCaptureKey(UINT vk, bool repeat)
{
	if (repeat)
		return;
	if (gHk.capture < 0) {
		if (vk == VK_ESCAPE || vk == VK_RETURN)
			gHk.done = true;
		else if (!HkKeyDown(gHk.heldVk) && HotkeyChar(vk))
			gHk.heldVk = vk;
		return;
	}
	if (vk == VK_ESCAPE) {
		gHk.capture = -1;
		return;
	}
	if (vk == VK_RETURN) {
		if (gHk.pending >= 0)
			HkCommit();
		else
			gHk.error = L"Press the new keys first (Esc cancels).";
		return;
	}
	if (vk == VK_BACK || vk == VK_DELETE) {
		gHk.pending = 0;
		gHk.pendingVk = 0;
		gHk.error.clear();
		return;
	}
	if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || (vk >= VK_LSHIFT && vk <= VK_RMENU) || vk == VK_LWIN || vk == VK_RWIN)
		return;

	const int c = HotkeyChar(vk);
	if (!c) {
		gHk.error = L"ZBrush can't use that key for a hotkey: use a letter, number or symbol.";
		return;
	}
	const int first = gHk.heldVk != vk && HkKeyDown(gHk.heldVk) ? HotkeyChar(gHk.heldVk) : 0;
	if (!first)
		gHk.heldVk = vk;
	gHk.pending = (first << 16) | c | HotkeyMods();
	gHk.pendingVk = vk;
	gHk.error.clear();
	const std::wstring t = HotkeyTaken(gHk.pending);
	if (!t.empty())
		gHk.error = L"Taken: ZBrush uses it for " + t + L". Enter sets it anyway.";
}

static void HkReleaseKey(UINT vk)
{
	if (vk == gHk.heldVk)
		gHk.heldVk = 0;
	if (vk == gHk.lastKeyVk)
		gHk.lastKeyVk = 0;
}

static void CompatShowNow(HWND owner);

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
			HkStartCapture(h);
		} else if (h == 100) {
			for (int i = 0; i < kHotkeyCount; ++i)
				gHk.code[i] = kHotkeyDefaults[i];
			HkCheckTaken();
			gHk.note = L"Jef's default hotkeys are back.";
			int taken = 0;
			for (const std::wstring& t : gHk.taken)
				taken += !t.empty();
			if (taken)
				gHk.note += L" " + std::to_wstring(taken) + (taken == 1 ? L" of them is" : L" of them are") + L" also ZBrush's (in red).";
		} else if (h == 101) {
			gHk.done = true;
		} else if (h == 102) {
			gHk.hover = -1;
			CompatShowNow(w);
		}
		InvalidateRect(w, nullptr, FALSE);
		return 0;
	}
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
		HkCaptureKey(static_cast<UINT>(wp), (lp & (1L << 30)) != 0);
		InvalidateRect(w, nullptr, FALSE);
		return 0;
	case WM_KEYUP:
	case WM_SYSKEYUP:
		HkReleaseKey(static_cast<UINT>(wp));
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

static void RunJefModal(HWND window, HWND owner, HWND focus, const bool& closing)
{
	BeginJefModal(owner);
	ShowWindow(window, SW_SHOW);
	SetForegroundWindow(window);
	SetFocus(focus ? focus : window);
	MSG message = {};
	BOOL got = TRUE;
	while (!closing && IsWindow(window) && (got = GetMessageW(&message, nullptr, 0, 0)) > 0) {
		const bool forDialog = message.hwnd == window || IsChild(window, message.hwnd);
		if (forDialog && message.message == WM_KEYDOWN && message.wParam == VK_ESCAPE)
			break;
		if (!forDialog || !IsDialogMessageW(window, &message)) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	EndJefModal(window, owner);
	if (got == 0)
		PostQuitMessage(static_cast<int>(message.wParam));
}

static void DarkJefCaption(HWND window)
{
	if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {
		using SetAttr = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
		if (auto set = reinterpret_cast<SetAttr>(GetProcAddress(dwm, "DwmSetWindowAttribute"))) {
			const BOOL on = TRUE;
			set(window, 20, &on, sizeof on);
		}
		FreeLibrary(dwm);
	}
}

struct GuideWindow {
	std::wstring editHint;
	double scale = 1;
	HFONT text = nullptr, heading = nullptr;
	bool closing = false;

	RECT rect(int x, int y, int width, int height) const
	{
		return {std::lround(x * scale), std::lround(y * scale), std::lround((x + width) * scale), std::lround((y + height) * scale)};
	}
};

static LRESULT CALLBACK GuideProc(HWND window, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_NCCREATE) {
		const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
	}
	auto* guide = reinterpret_cast<GuideWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT: {
		PAINTSTRUCT paint;
		HDC dc = BeginPaint(window, &paint);
		RECT client;
		GetClientRect(window, &client);
		HkFill(dc, client, RGB(35, 35, 35));
		SetBkMode(dc, TRANSPARENT);
		const COLORREF text = RGB(235, 235, 235);
		HkText(dc, L"Setting up your references", guide->rect(20, 15, 560, 32), guide->heading, text, DT_SINGLELINE | DT_VCENTER);
		HkText(dc, guide->editHint, guide->rect(20, 53, 560, 45), guide->text, text, DT_WORDBREAK | DT_END_ELLIPSIS);
		const wchar_t* instructions[] = {
			L"1. Use Load References to add, preview and select each view's reference.",
			L"2. Snap the camera to that view.",
			L"3. Click Auto Fit to Model to line the image up with the model.",
			L"4. Repeat steps 1 to 3 for each of your references.",
			L"5. Switch to PureRef Mode.",
			L"6. You can also load a PureRef file in Board Mode."
		};
		int y = 101;
		for (const wchar_t* line : instructions) {
			HkText(dc, line, guide->rect(20, y, 560, 24), guide->text, text, DT_SINGLELINE | DT_VCENTER);
			y += 25;
		}
		EndPaint(window, &paint);
		return 0;
	}
	case WM_COMMAND:
		if (LOWORD(wp) != IDOK && LOWORD(wp) != IDCANCEL)
			break;
		[[fallthrough]];
	case WM_CLOSE:
		guide->closing = true;
		return 0;
	}
	return DefWindowProcW(window, msg, wp, lp);
}

ZFUNC RSGuide(char*, double binding, char*, int, char*, int, char**)
{
	if (gNativeModalActive)
		return 0;
	const HINSTANCE instance = reinterpret_cast<HINSTANCE>(&__ImageBase);
	static bool registered = false;
	if (!registered) {
		WNDCLASSW wc = {};
		wc.lpfnWndProc = GuideProc;
		wc.hInstance = instance;
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
		wc.lpszClassName = L"JefGuide";
		registered = RegisterClassW(&wc) != 0;
	}
	GuideWindow guide;
	guide.editHint = GuideEditHint(binding, CurrentControlLocation("Transform:Edit"));
	HWND owner = HkOwner();
	HDC screen = GetDC(owner);
	const int dpi = GetDeviceCaps(screen, LOGPIXELSY);
	ReleaseDC(owner, screen);
	if (dpi > 0)
		guide.scale = dpi / 96.0;
	RECT area = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
	MONITORINFO monitor = {sizeof monitor};
	if (GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTOPRIMARY), &monitor))
		area = monitor.rcWork;
	guide.scale = std::min({guide.scale, (area.right - area.left) / 628.0, (area.bottom - area.top) / 346.0});
	const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU, ex = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;
	RECT frame = guide.rect(0, 0, 600, 286);
	AdjustWindowRectEx(&frame, style, FALSE, ex);
	RECT centre = area;
	if (owner)
		GetWindowRect(owner, &centre);
	const LONG width = frame.right - frame.left, height = frame.bottom - frame.top;
	const LONG x = std::clamp((centre.left + centre.right - width) / 2, area.left, std::max(area.left, area.right - width));
	const LONG y = std::clamp((centre.top + centre.bottom - height) / 2, area.top, std::max(area.top, area.bottom - height));
	HWND window = CreateWindowExW(ex, L"JefGuide", L"Jef Guide", style, x, y, width, height, owner, nullptr, instance, &guide);
	if (!window)
		return 0;
	guide.text = CreateFontW(-std::lround(16 * guide.scale), 0, 0, 0, FW_NORMAL, 0, 0, 0,
		DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
	guide.heading = CreateFontW(-std::lround(23 * guide.scale), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0,
		DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
	const RECT button = guide.rect(484, 244, 96, 28);
	HWND close = CreateWindowExW(0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
		button.left, button.top, button.right - button.left, button.bottom - button.top, window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)), instance, nullptr);
	SendMessageW(close, WM_SETFONT, reinterpret_cast<WPARAM>(guide.text), 0);
	DarkJefCaption(window);
	RunJefModal(window, owner, close, guide.closing);
	DeleteObject(guide.text);
	DeleteObject(guide.heading);
	return 1;
}

// The Load References window is opened from the main JEF menu.
enum { kReferencesViewButton = 100, kReferencesImageButton = 140, kReferencesAdd = 150, kReferencesRemove, kReferencesFitAll,
	kReferencesAdvanced, kReferencesSubject, kReferencesResetSubject, kReferencesMatchPoint, kReferencesMore, kReferencesAtlasGrid, kReferencesAtlasButton = 200 };
static constexpr int kReferenceViewColumns = 8, kReferenceViewRows = 5, kReferenceViewRow = 90;
static constexpr int kReferenceViewOffset = 36, kReferenceExtraHeight = kReferenceViewRows * kReferenceViewRow;
static constexpr int kReferencesWidth = 760, kReferencesHeight = 611 + kReferenceViewOffset, kReferencesContentW = kReferencesWidth - 28;
static constexpr int kReferenceViewGap = 4, kReferenceViewCardW = (kReferencesContentW - (kReferenceViewColumns - 1) * kReferenceViewGap) / kReferenceViewColumns;
static constexpr int kReferenceViewCardH = 74, kReferencePreviewW = kReferencesContentW - 16, kReferencePreviewH = 202;
static constexpr const wchar_t* kReferenceViewRowNames[] = {L"Top", L"Looking down", L"Level", L"Looking up", L"Bottom"};
static constexpr int kReferenceAtlasOrder[] = {
	4, 26, 27, 28, 29, 30, 31, 32,
	10, 11, 12, 13, 14, 15, 16, 17,
	0, 6, 3, 7, 1, 8, 2, 9,
	18, 19, 20, 21, 22, 23, 24, 25,
	5, 33, 34, 35, 36, 37, 38, 39
};
static constexpr int kReferenceAdvancedRow = 36;
static constexpr UINT_PTR kReferencePreviewTimer = 1;

struct ReferencePreviewRequest {
	std::string image;
	std::wstring project, subject;
	bool operator==(const ReferencePreviewRequest&) const = default;
};

struct CachedReferencePreview {
	std::string image;
	std::wstring project;
	std::shared_ptr<Gdiplus::Bitmap> preview;
	auto_fit_subject::Image subjectImage;
};

struct ReferencePreviewJob {
	std::mutex mutex;
	ReferencePreviewRequest request;
	std::shared_ptr<Gdiplus::Bitmap> preview;
	auto_fit_subject::Image subjectImage;
	auto_fit_subject::Mask subjectMask;
	// The worker keeps the most recently used previews for this dialog.
	std::vector<CachedReferencePreview> cache;
	bool running = false, previewReady = false;
};

struct ReferenceMenu {
	double scale = 1;
	HFONT font = nullptr, small = nullptr, heading = nullptr;
	double anchor[6] = {};
	bool standIn = false;  // no model in Edit: anchor is the stand-in camera's
	int view = 0, active = 0, count[kDefaultView] = {}, renderedView = -1;
	std::wstring file, notice, addUnavailable, subjectPath;
	ReferencePreviewRequest previewRequest;
	std::shared_ptr<Gdiplus::Bitmap> preview;
	std::unique_ptr<Gdiplus::Bitmap> subjectOverlay;
	auto_fit_subject::Image subjectImage;
	auto_fit_subject::Mask subjectMask;
	std::vector<auto_fit_subject::Mark> marks;
	bool editingSubject = false, choosingPoint = false, guidedFit = false;
	std::shared_ptr<ReferencePreviewJob> previewJob;
	bool loadingPreview = false;
	bool advanced = false, additional = false;
	HWND atlasWindow = nullptr;
	Buffer32 atlasBuffer, dialogBuffer;
	bool atlasDirty = true, atlasFocused = false;
	int atlasFocus = -1, atlasPressed = -1;
	~ReferenceMenu() { atlasBuffer.Free(); dialogBuffer.Free(); }
	int viewOffset() const { return kReferenceViewOffset + (additional ? kReferenceExtraHeight : 0); }
	int contentHeight() const { return kReferencesHeight + (additional ? kReferenceExtraHeight : 0) + (advanced ? kReferenceAdvancedRow : 0); }
	bool addedView = false, fitAll = false, closing = false;

	RECT rect(int x, int y, int w, int h) const
	{
		return {std::lround(x * scale), std::lround(y * scale), std::lround((x + w) * scale), std::lround((y + h) * scale)};
	}
};

// The default CamView sheet contains the low-poly head and colored axis
// controls. Remove the latter from the thumbnails, keeping the head artwork.
static bool RemoveCamViewAxes(Gdiplus::Bitmap& image)
{
	Gdiplus::BitmapData data = {};
	const int width = image.GetWidth(), height = image.GetHeight();
	Gdiplus::Rect area(0, 0, width, height);
	if (image.LockBits(&area, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &data) != Gdiplus::Ok)
		return false;
	for (int y = 0; y < height; ++y) {
		auto* row = reinterpret_cast<uint32_t*>(static_cast<unsigned char*>(data.Scan0) + y * data.Stride);
		for (int x = 0; x < width; ++x) {
			const int r = (row[x] >> 16) & 255, g = (row[x] >> 8) & 255, b = row[x] & 255;
			if (std::max({r, g, b}) - std::min({r, g, b}) > 8)
				row[x] = 0xff000000u;
		}
	}
	image.UnlockBits(&data);
	return true;
}

// Load ZBrush's installed head atlas. Older releases store a raw RGB
// composite in a PSD; newer releases store the equivalent PNG.
static std::unique_ptr<Gdiplus::Bitmap> LoadCamViewAtlas(const std::wstring& folder)
{
	const int width = 1880, height = 1280;
	StartGdiplus();
	for (const wchar_t* dir : {L"ZData\\CamView\\", L"ZStartup\\CamView\\"}) {
		const std::wstring base = folder + dir + L"Default";
		const auto png = base + L".png";
		if (GetFileAttributesW(png.c_str()) != INVALID_FILE_ATTRIBUTES) {
			auto image = std::unique_ptr<Gdiplus::Bitmap>(Gdiplus::Bitmap::FromFile(png.c_str()));
			if (image && image->GetLastStatus() == Gdiplus::Ok && image->GetWidth() == width && image->GetHeight() == height) {
				auto atlas = std::unique_ptr<Gdiplus::Bitmap>(image->Clone(0, 0, width, height, PixelFormat32bppARGB));
				if (atlas && RemoveCamViewAxes(*atlas))
					return atlas;
			}
		}
		FILE* f = _wfopen((base + L".PSD").c_str(), L"rb");
		if (!f)
			continue;
		unsigned char header[40] = {};
		const unsigned char expected[] = {
			'8', 'B', 'P', 'S', 0, 1, 0, 0, 0, 0, 0, 0, 0, 3,
			0, 0, 5, 0, 0, 0, 7, 88, 0, 8, 0, 3,
			0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
		};
		const size_t pixels = static_cast<size_t>(width) * height;
		std::vector<unsigned char> rgb(pixels * 3);
		const bool read = fread(header, 1, sizeof header, f) == sizeof header &&
			memcmp(header, expected, sizeof expected) == 0 && fread(rgb.data(), 1, rgb.size(), f) == rgb.size();
		fclose(f);
		if (!read)
			continue;
		auto image = std::make_unique<Gdiplus::Bitmap>(width, height, PixelFormat32bppARGB);
		Gdiplus::BitmapData data = {};
		Gdiplus::Rect area(0, 0, width, height);
		if (image->LockBits(&area, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &data) != Gdiplus::Ok)
			continue;
		for (int y = 0; y < height; ++y) {
			auto* row = reinterpret_cast<uint32_t*>(static_cast<unsigned char*>(data.Scan0) + y * data.Stride);
			for (int x = 0; x < width; ++x) {
				const size_t i = static_cast<size_t>(y) * width + x;
				row[x] = 0xff000000u | (uint32_t(rgb[i]) << 16) | (uint32_t(rgb[pixels + i]) << 8) | rgb[2 * pixels + i];
			}
		}
		image->UnlockBits(&data);
		if (RemoveCamViewAxes(*image))
			return image;
	}
	return nullptr;
}

static std::wstring CamViewCardName(int slot)
{
	const SnapView& view = kSnapViews[slot];
	// The row identifies elevation; its buttons repeat the compass labels.
	return Widen(kSnapViews[kPureRefViewOrder[(view.yaw / 45 + 8) % 8]].name);
}

struct CamViewThumbs {
	HDC dc = nullptr;
	HBITMAP bitmap = nullptr;
	HGDIOBJ previous = nullptr;
	int width = 0, height = 0;

	void Reset()
	{
		if (dc) {
			if (previous) SelectObject(dc, previous);
			DeleteDC(dc);
		}
		if (bitmap) DeleteObject(bitmap);
		dc = nullptr;
		bitmap = nullptr;
		previous = nullptr;
		width = height = 0;
	}

	~CamViewThumbs() { Reset(); }
	CamViewThumbs() = default;
	CamViewThumbs(const CamViewThumbs&) = delete;
	CamViewThumbs& operator=(const CamViewThumbs&) = delete;
};

static CamViewThumbs gCamViewThumbs;

// The default sheet's 235x256 tiles reserve their right side for the
// axes. Cache the common head crop, preserving scale across all tiles.
static bool PrepareCamViewThumbs(const std::wstring& folder, int height)
{
	const int tileW = 235, tileH = 256, sourceW = 184, sourceH = 211, sourceY = 45;
	const int width = std::max(1, static_cast<int>(std::lround(height * sourceW / static_cast<double>(sourceH))));
	auto& cache = gCamViewThumbs;
	if (cache.dc && cache.height == height)
		return true;
	auto atlas = LoadCamViewAtlas(folder);
	if (!atlas)
		return false;
	Gdiplus::BitmapData data = {};
	Gdiplus::Rect area(0, 0, atlas->GetWidth(), atlas->GetHeight());
	if (atlas->LockBits(&area, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok)
		return false;

	cache.Reset();
	BITMAPINFO info = {};
	info.bmiHeader.biSize = sizeof info.bmiHeader;
	info.bmiHeader.biWidth = width * 8;
	info.bmiHeader.biHeight = -height * 5;
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;
	void* bits = nullptr;
	cache.dc = CreateCompatibleDC(nullptr);
	cache.bitmap = CreateDIBSection(cache.dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (!cache.dc || !cache.bitmap || !bits) {
		atlas->UnlockBits(&data);
		cache.Reset();
		return false;
	}
	cache.previous = SelectObject(cache.dc, cache.bitmap);
	cache.width = width;
	cache.height = height;
	// Average source pixels into each destination pixel in premultiplied
	// BGRA. Black is the atlas background, so it contributes zero alpha.
	auto* destination = static_cast<uint32_t*>(bits);
	for (int row = 0; row < 5; ++row)
		for (int col = 0; col < 8; ++col)
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x) {
					const int x0 = x * sourceW / width, x1 = std::max(x0 + 1, (x + 1) * sourceW / width);
					const int y0 = y * sourceH / height, y1 = std::max(y0 + 1, (y + 1) * sourceH / height);
					unsigned red = 0, green = 0, blue = 0, alpha = 0;
					for (int sy = y0; sy < y1; ++sy) {
						const auto* source = reinterpret_cast<const uint32_t*>(static_cast<const unsigned char*>(data.Scan0) +
							(row * tileH + sourceY + sy) * data.Stride);
						for (int sx = x0; sx < x1; ++sx) {
							const uint32_t pixel = source[col * tileW + sx];
							const unsigned r = (pixel >> 16) & 255, g = (pixel >> 8) & 255, b = pixel & 255;
							if (std::max({r, g, b}) <= 5)
								continue;
							red += r; green += g; blue += b; alpha += 255;
						}
					}
					const unsigned count = (x1 - x0) * (y1 - y0);
					destination[(row * height + y) * width * 8 + col * width + x] =
						((alpha / count) << 24) | ((red / count) << 16) | ((green / count) << 8) | blue / count;
				}
	atlas->UnlockBits(&data);
	return true;
}

static void DrawCamViewHead(HDC dc, const ReferenceMenu& menu, int slot, const RECT& card)
{
	const auto& cache = gCamViewThumbs;
	if (!cache.dc || cache.height != std::max(1, static_cast<int>(std::lround(49 * menu.scale))))
		return;
	const SnapView& view = kSnapViews[slot];
	const int col = (view.yaw / 45 + 8) % 8, row = 2 - view.pitch / 45;
	const int x = (card.left + card.right - cache.width) / 2, y = card.top + std::lround(menu.scale);
	const BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
	AlphaBlend(dc, x, y, cache.width, cache.height, cache.dc, col * cache.width, row * cache.height, cache.width, cache.height, blend);
}

// Owner-drawn buttons normally emit BN_DOUBLECLICKED for the second press,
// instead of the ordinary BN_CLICKED on release. A fold button is a toggle:
// handle every press/release pair as a separate click, even a rapid pair.
static LRESULT CALLBACK ReferenceFoldButtonProc(HWND window, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR)
{
	if (msg == WM_LBUTTONDBLCLK)
		msg = WM_LBUTTONDOWN;
	if (msg == WM_NCDESTROY)
		RemoveWindowSubclass(window, ReferenceFoldButtonProc, id);
	return DefSubclassProc(window, msg, wp, lp);
}

static HWND CreateReferenceButton(HWND window, int id, const wchar_t* label, const RECT& r, bool visible = true)
{
	HWND button = CreateWindowExW(0, L"BUTTON", label, WS_CHILD | (visible ? WS_VISIBLE : 0) | WS_TABSTOP | BS_OWNERDRAW,
		r.left, r.top, r.right - r.left, r.bottom - r.top, window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), reinterpret_cast<HINSTANCE>(&__ImageBase), nullptr);
	if (button && (id == kReferencesMore || id == kReferencesAdvanced))
		SetWindowSubclass(button, ReferenceFoldButtonProc, 1, 0);
	return button;
}

static std::wstring ReferenceViewButtonLabel(int slot, int count)
{
	return Widen(kSnapViews[slot].name) + L", " + std::to_wstring(count) + L" of " + std::to_wstring(kReferencesPerView) + L" images";
}

// One window holds the entire grid. Its cached back buffer replaces the 40
// separate button windows whose show/hide and painting dominated the toggle.
static LRESULT CALLBACK ReferenceAtlasProc(HWND window, UINT msg, WPARAM wp, LPARAM lp);

static void EnsureAdditionalViews(HWND window, ReferenceMenu& menu)
{
	if (menu.atlasWindow)
		return;
	const int thumbHeight = std::max(1, static_cast<int>(std::lround(49 * menu.scale)));
	if (!gCamViewThumbs.dc || gCamViewThumbs.height != thumbHeight) {
		wchar_t exe[MAX_PATH] = {};
		if (GetModuleFileNameW(nullptr, exe, MAX_PATH))
			PrepareCamViewThumbs(FolderOf(exe), thumbHeight);
	}
	const HINSTANCE instance = reinterpret_cast<HINSTANCE>(&__ImageBase);
	const wchar_t* className = L"JefReferenceAtlas";
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW wc = {sizeof wc};
		wc.lpfnWndProc = ReferenceAtlasProc;
		wc.hInstance = instance;
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
		wc.lpszClassName = className;
		registered = RegisterClassExW(&wc) != 0;
	}
	const RECT r = menu.rect(0, 172, kReferencesWidth, kReferenceExtraHeight);
	menu.atlasWindow = CreateWindowExW(0, className, L"Additional reference views", WS_CHILD | WS_TABSTOP,
		r.left, r.top, r.right - r.left, r.bottom - r.top, window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(kReferencesAtlasGrid)), instance, &menu);
}

static void InvalidateReferenceAtlas(ReferenceMenu& menu)
{
	menu.atlasDirty = true;
	if (menu.atlasWindow && menu.additional)
		InvalidateRect(menu.atlasWindow, nullptr, FALSE);
}

static void ResizeReferenceMenu(HWND window, const ReferenceMenu& menu)
{
	RECT outer = {}, client = {};
	if (!GetWindowRect(window, &outer) || !GetClientRect(window, &client))
		return;
	const int height = menu.rect(0, 0, 0, menu.contentHeight()).bottom + (outer.bottom - outer.top) - client.bottom;
	MONITORINFO monitor = {sizeof monitor};
	LONG top = outer.top;
	if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
		top = std::max(monitor.rcWork.top, std::min(top, monitor.rcWork.bottom - height));
	// Do not invalidate the disabled ZBrush window when newly exposing it.
	// All child moves and the dialog resize are complete before one repaint.
	SetWindowPos(window, nullptr, outer.left, top, outer.right - outer.left, height,
		SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_DEFERERASE);
	if (gNativeModalActive)
		InterlockedExchange(&gCanvasDeferred, 1);  // refresh the owner after the dialog closes
	RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_NOERASE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

static void PositionReferenceActions(HWND window, const ReferenceMenu& menu)
{
	const int offset = menu.viewOffset();
	struct Move { HWND window; RECT r; UINT flags; };
	std::vector<Move> moves;
	moves.reserve(kReferencesPerView + 8);
	constexpr UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_DEFERERASE;
	const auto move = [&](int id, int x, int y, int width, int height, UINT extra = 0) {
		if (HWND control = GetDlgItem(window, id))
			moves.push_back({control, menu.rect(x, y + offset, width, height), flags | extra});
	};
	for (int i = 0; i < kReferencesPerView; ++i)
		move(kReferencesImageButton + i, 14 + i * 123, 172, 117, 34);
	move(kReferencesAdd, 14, 216, 363, 30);
	move(kReferencesRemove, 383, 216, 363, 30);
	move(kReferencesFitAll, 14, 252, kReferencesContentW, 30);
	move(kReferencesAdvanced, 14, 549, kReferencesContentW, 30);
	const UINT advanced = menu.advanced ? SWP_SHOWWINDOW : SWP_HIDEWINDOW;
	move(kReferencesSubject, 14, 549 + kReferenceAdvancedRow, 240, 30, advanced);
	move(kReferencesResetSubject, 260, 549 + kReferenceAdvancedRow, 240, 30, advanced);
	move(kReferencesMatchPoint, 506, 549 + kReferenceAdvancedRow, 240, 30, advanced);
	if (menu.atlasWindow)
		moves.push_back({menu.atlasWindow, menu.rect(0, 172, kReferencesWidth, kReferenceExtraHeight),
			flags | (menu.additional ? SWP_SHOWWINDOW : SWP_HIDEWINDOW)});
	HDWP batch = BeginDeferWindowPos(static_cast<int>(moves.size()));
	for (const auto& m : moves) {
		if (!batch)
			break;
		batch = DeferWindowPos(batch, m.window, nullptr, m.r.left, m.r.top, m.r.right - m.r.left, m.r.bottom - m.r.top, m.flags);
	}
	if (batch && EndDeferWindowPos(batch))
		return;
	for (const auto& m : moves)
		SetWindowPos(m.window, nullptr, m.r.left, m.r.top, m.r.right - m.r.left, m.r.bottom - m.r.top, m.flags);
}

static void RequestReferencePreview(HWND window, ReferenceMenu& menu, ReferencePreviewRequest request);

static void ToggleReferenceAdvanced(HWND window, ReferenceMenu& menu)
{
	menu.advanced = !menu.advanced;
	if (menu.advanced && !menu.subjectPath.empty() && menu.previewRequest.subject.empty()) {
		auto request = menu.previewRequest;
		request.subject = menu.subjectPath;
		RequestReferencePreview(window, menu, std::move(request));
		EnableWindow(GetDlgItem(window, kReferencesSubject), FALSE);
		EnableWindow(GetDlgItem(window, kReferencesResetSubject), FALSE);
		EnableWindow(GetDlgItem(window, kReferencesMatchPoint), FALSE);
	}
	PositionReferenceActions(window, menu);
	ResizeReferenceMenu(window, menu);
}

static void ToggleAdditionalViews(HWND window, ReferenceMenu& menu)
{
	menu.additional = !menu.additional;
	if (menu.additional)
		EnsureAdditionalViews(window, menu);
	else if (menu.atlasWindow && GetFocus() == menu.atlasWindow)
		SetFocus(GetDlgItem(window, kReferencesMore));
	PositionReferenceActions(window, menu);
	ResizeReferenceMenu(window, menu);
}

static RECT ReferencePreviewFit(const RECT& area, int width, int height)
{
	if (width <= 0 || height <= 0 || area.right <= area.left || area.bottom <= area.top)
		return {area.left, area.top, area.left, area.top};
	const double scale = std::min((area.right - area.left) / static_cast<double>(width),
		(area.bottom - area.top) / static_cast<double>(height));
	const LONG w = std::max(1L, std::lround(width * scale)), h = std::max(1L, std::lround(height * scale));
	const LONG x = area.left + (area.right - area.left - w) / 2, y = area.top + (area.bottom - area.top - h) / 2;
	return {x, y, x + w, y + h};
}

static std::unique_ptr<Gdiplus::Bitmap> LoadReferencePreview(const std::wstring& path, int width, int height,
	auto_fit_subject::Image* subject = nullptr)
{
	if (path.empty())
		return nullptr;
	std::vector<uint32_t> pixels;
	auto original = OpenBitmap(path, pixels);
	if (!original || !original->GetHeight())
		return nullptr;
	if (subject)
		*subject = auto_fit_subject::ReadImage(*original);
	const RECT bounds = ReferencePreviewFit({0, 0, width, height}, original->GetWidth(), original->GetHeight());
	const int w = bounds.right - bounds.left, h = bounds.bottom - bounds.top;
	auto preview = std::make_unique<Gdiplus::Bitmap>(w, h, PixelFormat32bppARGB);
	Gdiplus::Graphics graphics(preview.get());
	graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
	graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
	if (graphics.DrawImage(original.get(), 0, 0, w, h) != Gdiplus::Ok)
		return nullptr;
	return preview;
}

static void RequestReferencePreview(HWND window, ReferenceMenu& menu, ReferencePreviewRequest request)
{
	const bool sameImage = request.image == menu.previewRequest.image && request.project == menu.previewRequest.project;
	menu.previewRequest = request;
	if (!sameImage)
		menu.preview.reset();
	menu.subjectImage = {};
	menu.subjectMask = {};
	menu.subjectOverlay.reset();
	const bool hasImage = !request.image.empty();
	menu.loadingPreview = hasImage && !menu.preview;
	if (!menu.previewJob)
		menu.previewJob = std::make_shared<ReferencePreviewJob>();
	const auto job = menu.previewJob;
	bool start = false;
	{
		std::lock_guard lock(job->mutex);
		job->request = std::move(request);
		job->preview.reset();
		job->previewReady = false;
		job->subjectImage = {};
		job->subjectMask = {};
		start = !job->request.image.empty() && !job->running;
		if (start)
			job->running = true;
	}
	if (start) {
		const int width = std::lround(kReferencePreviewW * menu.scale), height = std::lround(kReferencePreviewH * menu.scale);
		// The worker owns its state. File resolution, decoding and subject-mask
		// reads can touch shared storage, so none run on the dialog thread.
		std::thread([job, width, height] {
			std::unique_lock lock(job->mutex);
			for (;;) {
				const ReferencePreviewRequest request = job->request;
				lock.unlock();
				std::shared_ptr<Gdiplus::Bitmap> preview;
				auto_fit_subject::Image image;
				auto_fit_subject::Mask mask;
				if (!request.image.empty()) {
					auto& cache = job->cache;  // only the single preview worker accesses it
					const auto found = std::find_if(cache.begin(), cache.end(), [&](const CachedReferencePreview& entry) {
						return entry.image == request.image && entry.project == request.project;
					});
					if (found != cache.end()) {
						preview = found->preview;
						image = found->subjectImage;
						std::rotate(found, found + 1, cache.end());
					} else {
						const std::wstring source = ResolveImage(request.image, &request.project);
						preview = LoadReferencePreview(source, width, height, &image);
						if (preview && request.image.starts_with("@Jef\\")) {
							constexpr size_t maxCachedPreviews = 12;
							if (cache.size() == maxCachedPreviews)
								cache.erase(cache.begin());
							cache.push_back({request.image, request.project, preview, image});
						}
					}
				}
				lock.lock();
				if (!(request == job->request))
					continue;
				// Display the photo without waiting for a subject mask on shared storage.
				job->preview = std::move(preview);
				job->previewReady = true;
				lock.unlock();
				if (!request.subject.empty())
					mask = auto_fit_subject::Load(request.subject, image);
				lock.lock();
				if (request == job->request) {
					job->subjectImage = std::move(image);
					job->subjectMask = std::move(mask);
					job->running = false;
					return;
				}
			}
		}).detach();
	}
	if (hasImage)
		SetTimer(window, kReferencePreviewTimer, 30, nullptr);
	else
		KillTimer(window, kReferencePreviewTimer);
}

static void UpdateSubjectOverlay(ReferenceMenu& menu)
{
	menu.subjectOverlay.reset();
	if (!menu.editingSubject || !auto_fit_subject::Usable(menu.subjectMask))
		return;
	const auto& mask = menu.subjectMask;
	menu.subjectOverlay = std::make_unique<Gdiplus::Bitmap>(mask.w, mask.h, PixelFormat32bppARGB);
	Gdiplus::BitmapData bits;
	Gdiplus::Rect rect(0, 0, mask.w, mask.h);
	if (menu.subjectOverlay->LockBits(&rect, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &bits) == Gdiplus::Ok) {
		for (int y = 0; y < mask.h; ++y) {
			auto* row = reinterpret_cast<uint32_t*>(static_cast<unsigned char*>(bits.Scan0) + y * bits.Stride);
			for (int x = 0; x < mask.w; ++x)
				row[x] = mask.pixels[size_t(y) * mask.w + x] ? 0x35FFC470u : 0xAA121212u;
		}
		menu.subjectOverlay->UnlockBits(&bits);
	} else
		menu.subjectOverlay.reset();
}

static void UpdateSubjectControls(HWND window, const ReferenceMenu& menu)
{
	const bool available = !menu.subjectPath.empty() && !menu.subjectImage.pixels.empty();
	SetDlgItemTextW(window, kReferencesSubject, menu.editingSubject ? L"Use Mask" : L"Subject Mask");
	EnableWindow(GetDlgItem(window, kReferencesSubject), available && !menu.choosingPoint &&
		(!menu.editingSubject || auto_fit_subject::Usable(menu.subjectMask)));
	EnableWindow(GetDlgItem(window, kReferencesResetSubject), available && !menu.choosingPoint &&
		(menu.editingSubject || auto_fit_subject::Usable(menu.subjectMask)));
	EnableWindow(GetDlgItem(window, kReferencesMatchPoint), available && !menu.editingSubject && menu.anchor[0] > 0 && !menu.standIn && gMode != 2);
	InvalidateRect(window, nullptr, FALSE);
}

static void RefreshReferenceMenu(HWND window, ReferenceMenu& menu)
{
	const int previousView = menu.renderedView;
	const int previousActive = menu.active;
	std::array<int, kDefaultView> previousCounts;
	std::copy(std::begin(menu.count), std::end(menu.count), previousCounts.begin());
	ReferencePreviewRequest request;
	std::wstring subjectPath;
	EnterCriticalSection(&gOverlayLock);
	LoadViews();
	for (int i = 0; i < kDefaultView; ++i)
		menu.count[i] = ReferenceCount(i);
	menu.active = gReferences[menu.view].active;
	request.image = gViews[menu.view].path;
	if (!request.image.empty()) {
		request.project = ProjectFolder();
		if (menu.count[menu.view])
			subjectPath = auto_fit_subject::Path(menu.view, ActiveMaskId(menu.view));
	}
	LeaveCriticalSection(&gOverlayLock);
	menu.file = Widen(request.image.c_str());
	menu.file.erase(0, menu.file.find_last_of(L"\\/") + 1);
	if (menu.advanced || (subjectPath == menu.subjectPath && request.image == menu.previewRequest.image))
		request.subject = menu.advanced ? subjectPath : menu.previewRequest.subject;
	if (!(request == menu.previewRequest) || subjectPath != menu.subjectPath) {
		menu.subjectPath = std::move(subjectPath);
		menu.editingSubject = menu.choosingPoint = false;
		menu.marks.clear();
		RequestReferencePreview(window, menu, std::move(request));
	}
	for (int i = 0; i < kDefaultView; ++i) {
		const bool changed = previousView < 0 || previousCounts[i] != menu.count[i];
		const bool selected = previousView != menu.view && (i == previousView || i == menu.view);
		if (!changed && !selected)
			continue;
		const auto update = [&](int id) {
			if (HWND control = GetDlgItem(window, id)) {
				if (changed) SetWindowTextW(control, ReferenceViewButtonLabel(i, menu.count[i]).c_str());
				if (selected) InvalidateRect(control, nullptr, FALSE);
			}
		};
		if (i < kAxisViewCount) update(kReferencesViewButton + i);
		menu.atlasDirty = true;
	}
	if (menu.atlasDirty)
		InvalidateReferenceAtlas(menu);
	for (int i = 0; i < kReferencesPerView; ++i) {
		const HWND control = GetDlgItem(window, kReferencesImageButton + i);
		EnableWindow(control, i < menu.count[menu.view]);
		if (previousView != menu.view || (previousActive != menu.active && (i == previousActive || i == menu.active)))
			InvalidateRect(control, nullptr, FALSE);
	}
	EnableWindow(GetDlgItem(window, kReferencesAdd), menu.anchor[0] > 0 && menu.count[menu.view] < kReferencesPerView);
	EnableWindow(GetDlgItem(window, kReferencesRemove), menu.count[menu.view] > 0);
	const bool any = std::any_of(std::begin(menu.count), std::end(menu.count), [](int count) { return count > 0; });
	EnableWindow(GetDlgItem(window, kReferencesFitAll), menu.anchor[0] > 0 && !menu.standIn && any);
	menu.renderedView = menu.view;
	UpdateSubjectControls(window, menu);
}

static void ReferenceCard(HDC dc, const RECT& r, int radius, COLORREF color)
{
	HBRUSH fill = CreateSolidBrush(color);
	HGDIOBJ oldBrush = SelectObject(dc, fill);
	HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
	RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
	SelectObject(dc, oldPen);
	SelectObject(dc, oldBrush);
	DeleteObject(fill);
}

static void DrawReferenceButton(const DRAWITEMSTRUCT& item, const ReferenceMenu& menu)
{
	const int id = item.CtlID;
	const bool atlas = id >= kReferencesAtlasButton && id < kReferencesAtlasButton + kDefaultView;
	const bool quick = id >= kReferencesViewButton && id < kReferencesViewButton + kAxisViewCount;
	const bool view = quick || atlas;
	const bool image = id >= kReferencesImageButton && id < kReferencesImageButton + kReferencesPerView;
	const int index = id - (atlas ? kReferencesAtlasButton : quick ? kReferencesViewButton : kReferencesImageButton);
	const bool active = view ? index == menu.view : image && index == menu.active && menu.count[menu.view] > 0;
	const bool disabled = (item.itemState & ODS_DISABLED) != 0;
	const COLORREF bg = RGB(35, 35, 35);
	const COLORREF foreground = active ? RGB(27, 24, 21) : disabled ? RGB(99, 99, 99) : RGB(235, 235, 235);
	const COLORREF fill = active ? RGB(236, 147, 42) : disabled ? RGB(41, 41, 41) :
		item.itemState & ODS_SELECTED ? RGB(82, 82, 82) : RGB(62, 62, 62);
	const RECT r = item.rcItem;
	HDC dc = item.hDC;
	HGDIOBJ oldFont = GetCurrentObject(dc, OBJ_FONT);
	SetBkMode(dc, TRANSPARENT);
	HkFill(dc, r, bg);
	ReferenceCard(dc, r, std::lround(10 * menu.scale), fill);
	const UINT center = DT_SINGLELINE | DT_VCENTER | DT_CENTER;
	if (id == kReferencesAdvanced || id == kReferencesMore) {
		const LONG inset = std::lround(12 * menu.scale);
		const LONG label = r.left + std::lround(33 * menu.scale);
		const UINT left = DT_SINGLELINE | DT_VCENTER | DT_LEFT;
		const bool expanded = id == kReferencesMore ? menu.additional : menu.advanced;
		HkText(dc, expanded ? L"\u25BE" : L"\u25B8", {r.left + inset, r.top, label, r.bottom}, menu.font, foreground, left);
		HkText(dc, id == kReferencesMore ? L"Additional Options" : L"Advanced Settings", {label, r.top, r.right - inset, r.bottom}, menu.font, foreground, left);
	} else if (atlas) {
		DrawCamViewHead(dc, menu, index, r);
		const LONG labelTop = r.top + std::lround(50 * menu.scale);
		const LONG countTop = r.top + std::lround(62 * menu.scale);
		HkText(dc, CamViewCardName(index), {r.left, labelTop, r.right, countTop}, menu.small, foreground, center);
		HkText(dc, std::to_wstring(menu.count[index]) + L"/6", {r.left, countTop, r.right, r.bottom}, menu.small,
			active ? RGB(68, 46, 22) : RGB(176, 176, 176), center);
	} else if (quick) {
		const LONG mid = (r.top + r.bottom) / 2;
		const LONG shift = std::lround(3 * menu.scale);
		HkText(dc, Widen(kSnapViews[index].name), {r.left, r.top + shift, r.right, mid + shift}, menu.font, foreground, center);
		HkText(dc, std::to_wstring(menu.count[index]) + L"/6", {r.left, mid + shift, r.right, r.bottom - shift}, menu.small,
			active ? RGB(68, 46, 22) : RGB(176, 176, 176), center);
	} else {
		wchar_t label[64] = {};
		GetWindowTextW(item.hwndItem, label, static_cast<int>(std::size(label)));
		HkText(dc, label, r, image ? menu.heading : menu.font, foreground, center);
	}
	if (item.itemState & ODS_FOCUS) {
		RECT focus = r;
		InflateRect(&focus, -3, -3);
		DrawFocusRect(dc, &focus);
	}
	SelectObject(dc, oldFont);
}

static RECT ReferenceAtlasCardRect(const ReferenceMenu& menu, int index)
{
	const int row = index / kReferenceViewColumns, col = index % kReferenceViewColumns;
	return menu.rect(14 + col * (kReferenceViewCardW + kReferenceViewGap),
		16 + row * kReferenceViewRow, kReferenceViewCardW, kReferenceViewCardH);
}

static int ReferenceAtlasHit(const ReferenceMenu& menu, POINT point)
{
	for (int i = 0; i < kDefaultView; ++i) {
		const RECT r = ReferenceAtlasCardRect(menu, i);
		if (PtInRect(&r, point))
			return i;
	}
	return -1;
}

static void PaintReferenceAtlas(HDC out, const RECT& client, ReferenceMenu& menu)
{
	const bool resized = menu.atlasBuffer.w != client.right || menu.atlasBuffer.h != client.bottom;
	const bool buffered = menu.atlasBuffer.Resize(client.right, client.bottom);
	HDC dc = buffered ? menu.atlasBuffer.dc : out;
	if (menu.atlasDirty || resized || !buffered) {
		HkFill(dc, client, RGB(35, 35, 35));
		SetBkMode(dc, TRANSPARENT);
		for (int row = 0; row < kReferenceViewRows; ++row)
			HkText(dc, kReferenceViewRowNames[row], menu.rect(14, row * kReferenceViewRow, kReferencesContentW, 16),
				menu.small, RGB(178, 178, 178), DT_LEFT | DT_SINGLELINE | DT_VCENTER);
		for (int i = 0; i < kDefaultView; ++i) {
			DRAWITEMSTRUCT item = {};
			item.CtlID = kReferencesAtlasButton + kReferenceAtlasOrder[i];
			item.hDC = dc;
			item.rcItem = ReferenceAtlasCardRect(menu, i);
			if (menu.atlasFocused && menu.atlasFocus == i) item.itemState |= ODS_FOCUS;
			if (menu.atlasPressed == i) item.itemState |= ODS_SELECTED;
			DrawReferenceButton(item, menu);
		}
		menu.atlasDirty = !buffered;
	}
	if (buffered)
		BitBlt(out, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
}

static LRESULT CALLBACK ReferenceAtlasProc(HWND window, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_NCCREATE) {
		const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
	}
	auto* menu = reinterpret_cast<ReferenceMenu*>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (!menu)
		return DefWindowProcW(window, msg, wp, lp);
	const auto choose = [&](int index) {
		if (index >= 0 && index < kDefaultView)
			SendMessageW(GetParent(window), WM_COMMAND, MAKEWPARAM(kReferencesAtlasButton + kReferenceAtlasOrder[index], BN_CLICKED),
				reinterpret_cast<LPARAM>(window));
	};
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(window, &ps);
		RECT client;
		GetClientRect(window, &client);
		PaintReferenceAtlas(dc, client, *menu);
		EndPaint(window, &ps);
		return 0;
	}
	case WM_SETFOCUS:
		menu->atlasFocused = true;
		menu->atlasFocus = static_cast<int>(std::find(std::begin(kReferenceAtlasOrder), std::end(kReferenceAtlasOrder), menu->view) - std::begin(kReferenceAtlasOrder));
		if (menu->atlasFocus >= kDefaultView) menu->atlasFocus = 0;
		InvalidateReferenceAtlas(*menu);
		return 0;
	case WM_KILLFOCUS:
		menu->atlasFocused = false;
		InvalidateReferenceAtlas(*menu);
		return 0;
	case WM_LBUTTONDOWN: {
		const int index = ReferenceAtlasHit(*menu, {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))});
		if (index >= 0) {
			SetFocus(window);
			menu->atlasFocus = menu->atlasPressed = index;
			SetCapture(window);
			InvalidateReferenceAtlas(*menu);
		}
		return 0;
	}
	case WM_LBUTTONUP: {
		const int index = ReferenceAtlasHit(*menu, {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))});
		const bool clicked = index >= 0 && index == menu->atlasPressed;
		menu->atlasPressed = -1;
		if (GetCapture() == window) ReleaseCapture();
		InvalidateReferenceAtlas(*menu);
		if (clicked) choose(index);
		return 0;
	}
	case WM_CAPTURECHANGED:
		if (menu->atlasPressed >= 0) {
			menu->atlasPressed = -1;
			InvalidateReferenceAtlas(*menu);
		}
		return 0;
	case WM_GETDLGCODE:
		if (lp && (reinterpret_cast<MSG*>(lp)->wParam == VK_RETURN || reinterpret_cast<MSG*>(lp)->wParam == VK_SPACE))
			return DLGC_WANTARROWS | DLGC_WANTMESSAGE;
		return DLGC_WANTARROWS;
	case WM_KEYDOWN: {
		int index = std::clamp(menu->atlasFocus, 0, kDefaultView - 1);
		switch (wp) {
		case VK_LEFT: if (index % kReferenceViewColumns) --index; break;
		case VK_RIGHT: if (index % kReferenceViewColumns + 1 < kReferenceViewColumns) ++index; break;
		case VK_UP: if (index >= kReferenceViewColumns) index -= kReferenceViewColumns; break;
		case VK_DOWN: if (index + kReferenceViewColumns < kDefaultView) index += kReferenceViewColumns; break;
		case VK_HOME: index = 0; break;
		case VK_END: index = kDefaultView - 1; break;
		case VK_SPACE: case VK_RETURN: choose(index); return 0;
		default: return DefWindowProcW(window, msg, wp, lp);
		}
		if (index != menu->atlasFocus) {
			menu->atlasFocus = index;
			InvalidateReferenceAtlas(*menu);
		}
		return 0;
	}
	}
	return DefWindowProcW(window, msg, wp, lp);
}

static LRESULT CALLBACK ReferenceMenuProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_NCCREATE) {
		const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
		SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
	}
	auto* menu = reinterpret_cast<ReferenceMenu*>(GetWindowLongPtrW(w, GWLP_USERDATA));
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;
	case WM_CTLCOLORBTN:
		SetDCBrushColor(reinterpret_cast<HDC>(wp), RGB(35, 35, 35));
		return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
	case WM_CLOSE:
		menu->closing = true;
		return 0;
	case WM_DESTROY:
		if (menu->previewJob) {
			std::lock_guard lock(menu->previewJob->mutex);
			menu->previewJob->request = {};
		}
		return 0;
	case WM_TIMER: {
		if (wp != kReferencePreviewTimer || !menu->previewJob)
			break;
		bool previewReady = false, finished = false;
		{
			std::lock_guard lock(menu->previewJob->mutex);
			if (menu->previewJob->previewReady) {
				menu->preview = std::move(menu->previewJob->preview);
				menu->previewJob->previewReady = false;
				menu->loadingPreview = false;
				previewReady = true;
			}
			if (!menu->previewJob->running) {
				menu->subjectImage = std::move(menu->previewJob->subjectImage);
				menu->subjectMask = std::move(menu->previewJob->subjectMask);
				finished = true;
			}
		}
		if (finished) {
			menu->loadingPreview = false;
			UpdateSubjectControls(w, *menu);
			KillTimer(w, kReferencePreviewTimer);
		} else if (previewReady)
			InvalidateRect(w, nullptr, FALSE);
		return 0;
	}
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC output = BeginPaint(w, &ps);
		RECT client;
		GetClientRect(w, &client);
		// Reuse a full-size buffer so expanding never reallocates or exposes
		// a partly painted dialog. The paint DC clips out child controls.
		const int fullHeight = std::lround((kReferencesHeight + kReferenceExtraHeight + kReferenceAdvancedRow) * menu->scale);
		const bool buffered = menu->dialogBuffer.Resize(client.right, std::max<int>(client.bottom, fullHeight));
		HDC dc = buffered ? menu->dialogBuffer.dc : output;
		HGDIOBJ oldFont = GetCurrentObject(dc, OBJ_FONT);
		HkFill(dc, client, RGB(35, 35, 35));
		SetBkMode(dc, TRANSPARENT);
		int total = 0;
		for (int count : menu->count)
			total += count;
		const COLORREF text = RGB(235, 235, 235), dim = RGB(178, 178, 178);
		const UINT left = DT_SINGLELINE | DT_VCENTER | DT_LEFT, right = DT_SINGLELINE | DT_VCENTER | DT_RIGHT;
		const int count = menu->count[menu->view];
		HkText(dc, L"Load References", menu->rect(14, 8, 320, 30), menu->heading, text, left);
		HkText(dc, std::to_wstring(total) + L" / " + std::to_wstring(kDefaultView * kReferencesPerView) + L" images", menu->rect(334, 8, kReferencesWidth - 348, 30), menu->font, dim, right);
		HkText(dc, Widen(kSnapViews[menu->view].name) + L" references", menu->rect(14, 144 + menu->viewOffset(), 320, 24), menu->font, text, left);
		HkText(dc, std::to_wstring(count ? menu->active + 1 : 0) + L" of " + std::to_wstring(count),
			menu->rect(334, 144 + menu->viewOffset(), kReferencesWidth - 348, 24), menu->font, dim, right);
		ReferenceCard(dc, menu->rect(14, 286 + menu->viewOffset(), kReferencesContentW, 260), std::lround(10 * menu->scale), RGB(47, 47, 47));
		HkText(dc, L"Active reference", menu->rect(22, 290 + menu->viewOffset(), kReferencePreviewW, 18), menu->small, dim, left);
		HkText(dc, menu->file.empty() ? L"No image selected" : menu->file, menu->rect(22, 308 + menu->viewOffset(), kReferencePreviewW, 23), menu->font, text, left | DT_END_ELLIPSIS);
		const RECT previewArea = menu->rect(22, 336 + menu->viewOffset(), kReferencePreviewW, kReferencePreviewH);
		if (menu->preview) {
			const RECT r = ReferencePreviewFit(previewArea, menu->preview->GetWidth(), menu->preview->GetHeight());
			Gdiplus::Graphics graphics(dc);
			graphics.DrawImage(menu->preview.get(),
				Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
			if (menu->advanced && menu->subjectOverlay)
				graphics.DrawImage(menu->subjectOverlay.get(),
					Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
		} else if (!menu->file.empty())
			HkText(dc, menu->loadingPreview ? L"Loading preview..." : L"Preview unavailable", previewArea,
				menu->small, dim, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
		if (menu->advanced || (!menu->editingSubject && !menu->choosingPoint))
			HkText(dc, menu->notice, menu->rect(14, 586 + menu->viewOffset() + (menu->advanced ? kReferenceAdvancedRow : 0), kReferencesContentW, 22),
				menu->small, dim, left | DT_END_ELLIPSIS);
		SelectObject(dc, oldFont);
		if (buffered)
			BitBlt(output, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
		EndPaint(w, &ps);
		return 0;
	}
	case WM_DRAWITEM:
		DrawReferenceButton(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp), *menu);
		return TRUE;
	case WM_LBUTTONDOWN: {
		if (!menu->advanced || (!menu->editingSubject && !menu->choosingPoint) || !menu->preview)
			break;
		const POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
		const RECT frame = ReferencePreviewFit(menu->rect(22, 336 + menu->viewOffset(), kReferencePreviewW, kReferencePreviewH),
			menu->preview->GetWidth(), menu->preview->GetHeight());
		if (!PtInRect(&frame, pt)) break;
		const double x = (pt.x - frame.left + .5) / (frame.right - frame.left);
		const double y = (pt.y - frame.top + .5) / (frame.bottom - frame.top);
		if (menu->editingSubject) {
			if (menu->marks.size() == 32) menu->marks.erase(menu->marks.begin());
			menu->marks.push_back({x, y, !(wp & MK_SHIFT)});
			menu->subjectMask = auto_fit_subject::Segment(menu->subjectImage, menu->marks);
			UpdateSubjectOverlay(*menu);
			menu->notice = auto_fit_subject::Usable(menu->subjectMask) ? L"Click subject, Shift-click background, then Use Mask." :
				L"Add subject and background marks to separate the image.";
			UpdateSubjectControls(w, *menu);
		} else {
			EnterCriticalSection(&gOverlayLock);
			gFitPoint = {menu->view, ActiveMaskId(menu->view), gReferenceProjectRevision, menu->subjectImage.signature, x, y};
			LeaveCriticalSection(&gOverlayLock);
			menu->guidedFit = menu->closing = true;
		}
		return 0;
	}
	case WM_COMMAND: {
		const int id = LOWORD(wp);
		if (id == IDCANCEL) {
			menu->closing = true;
			return 0;
		}
		const int notification = HIWORD(wp);
		const bool fold = id == kReferencesMore || id == kReferencesAdvanced;
		if (notification != BN_CLICKED && !(fold && notification == BN_DOUBLECLICKED))
			break;
		if (id == kReferencesMore) {
			ToggleAdditionalViews(w, *menu);
			return 0;
		}
		if (id == kReferencesAdvanced) {
			ToggleReferenceAdvanced(w, *menu);
			return 0;
		}
		if (!menu->advanced && id >= kReferencesSubject && id <= kReferencesMatchPoint)
			return 0;
		if (id == kReferencesSubject) {
			if (menu->editingSubject) {
				menu->subjectMask.guided = true;
				if (auto_fit_subject::Save(menu->subjectPath, menu->subjectMask)) {
					menu->editingSubject = false;
					menu->marks.clear();
					menu->notice = L"Subject mask saved for Auto Fit.";
				} else menu->notice = L"The subject mask could not be saved.";
			} else {
				menu->editingSubject = true;
				if (!auto_fit_subject::Usable(menu->subjectMask))
					menu->subjectMask = auto_fit_subject::Segment(menu->subjectImage, {});
				menu->marks = menu->subjectMask.marks;
				menu->notice = L"Click subject, Shift-click background, then Use Mask.";
			}
			UpdateSubjectOverlay(*menu);
			UpdateSubjectControls(w, *menu);
			return 0;
		}
		if (id == kReferencesResetSubject) {
			menu->marks.clear();
			if (menu->editingSubject) {
				menu->subjectMask = auto_fit_subject::Segment(menu->subjectImage, {});
				menu->notice = L"Click subject, Shift-click background, then Use Mask.";
			} else if (jefstore::Erase(menu->subjectPath)) {
				menu->subjectMask = {};
				menu->notice = L"Reset to automatic subject selection.";
			} else menu->notice = L"The saved subject mask could not be cleared.";
			UpdateSubjectOverlay(*menu);
			UpdateSubjectControls(w, *menu);
			return 0;
		}
		if (id == kReferencesMatchPoint) {
			menu->choosingPoint = true;
			menu->notice = L"Click a distinct point on the reference, such as a corner.";
			UpdateSubjectControls(w, *menu);
			return 0;
		}
		if (id == kReferencesFitAll && IsWindowEnabled(GetDlgItem(w, kReferencesFitAll))) {
			menu->fitAll = true;
			gFitSummaryView = menu->view;
			menu->closing = true;
			return 0;
		}
		menu->notice.clear();
		if (id >= kReferencesViewButton && id < kReferencesViewButton + kAxisViewCount)
			menu->view = id - kReferencesViewButton;
		else if (id >= kReferencesAtlasButton && id < kReferencesAtlasButton + kDefaultView)
			menu->view = id - kReferencesAtlasButton;
		else if (id >= kReferencesImageButton && id < kReferencesImageButton + kReferencesPerView)
			SelectReference(menu->view, id - kReferencesImageButton);
		else if (id == kReferencesRemove)
			RemoveReference(menu->view);
		else if (id == kReferencesAdd && menu->anchor[0] > 0 && menu->count[menu->view] < kReferencesPerView) {
			const auto files = PickReferenceImages(w);
			const int added = AddReferenceImages(menu->view, menu->anchor, files, menu->standIn);
			menu->addedView = menu->addedView || (added > 0 && menu->count[menu->view] == 0);
			if (added < static_cast<int>(files.size()))
				menu->notice = std::to_wstring(added) + L" added. Each view holds up to six readable images.";
		}
		if (menu->anchor[0] <= 0)
			menu->notice = menu->addUnavailable;
		RefreshReferenceMenu(w, *menu);
		return 0;
	}
	}
	return DefWindowProcW(w, msg, wp, lp);
}

ZFUNC RSReferences(char* text, double editBinding, char*, int, char*, int, char**)
{
	if (ReferenceFitActive()) {
		gLoadImagesDeferred = true;
		return -1;
	}
	if (gLoadImagesOpen)
		return -1;
	ReferenceMenu menu;
	if (!text || sscanf(text, "%lf %lf %lf %lf %lf %lf", &menu.anchor[0], &menu.anchor[1], &menu.anchor[2],
			&menu.anchor[3], &menu.anchor[4], &menu.anchor[5]) != 6 || !gOverlay.visible)
		menu.anchor[0] = 0;
	// No model in Edit with the overlay on: images can still be added, on
	// the stand-in camera, and follow the first model's camera.
	if (menu.anchor[0] <= 0 && (!text || !*text) && gOverlay.visible) {
		EnterCriticalSection(&gOverlayLock);
		menu.anchor[0] = kStandInScale;
		menu.anchor[1] = gOverlay.docW * 0.5;
		menu.anchor[2] = gOverlay.docH * 0.5;
		menu.anchor[3] = menu.anchor[4] = menu.anchor[5] = 0;
		LeaveCriticalSection(&gOverlayLock);
		menu.standIn = true;
	}
	if (menu.anchor[0] <= 0) {
		if (!text || !*text)
			menu.addUnavailable = EditRequiredNotice(editBinding);
		else if (!gOverlay.visible)
			menu.addUnavailable = L"Turn on Overlay to add images.";
		else
			menu.addUnavailable = L"ZBrush's model view is unavailable.";
		menu.notice = menu.addUnavailable;
	}
	EnsureLock();
	EnterCriticalSection(&gOverlayLock);
	LoadViews();
	const int selected = PanelSingleSlot();
	LeaveCriticalSection(&gOverlayLock);
	if (selected >= 0)
		menu.view = selected;
	if (!gFitSummary.empty()) {
		menu.notice = std::move(gFitSummary);
		gFitSummary.clear();
		if (gFitSummaryView >= 0)
			menu.view = gFitSummaryView;
		gFitSummaryView = -1;
	}
	menu.additional = menu.view >= kAxisViewCount;
	HWND owner = HkOwner();
	HDC screen = GetDC(owner);
	menu.scale = GetDeviceCaps(screen, LOGPIXELSY) / 96.0;
	ReleaseDC(owner, screen);
	if (menu.scale <= 0)
		menu.scale = 1;
	MONITORINFO monitor = {sizeof monitor};
	if (GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTOPRIMARY), &monitor)) {
		const RECT area = monitor.rcWork;
		menu.scale = std::min({menu.scale, (area.right - area.left) / (kReferencesWidth + 28.0),
			(area.bottom - area.top) / (kReferencesHeight + kReferenceExtraHeight + kReferenceAdvancedRow + 60.0)});
	}
	const HINSTANCE instance = reinterpret_cast<HINSTANCE>(&__ImageBase);
	const wchar_t* className = L"JefReferences";
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW wc = {sizeof wc};
		wc.lpfnWndProc = ReferenceMenuProc;
		wc.hInstance = instance;
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
		wc.lpszClassName = className;
		registered = RegisterClassExW(&wc) != 0;
	}
	const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, ex = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;
	RECT size = menu.rect(0, 0, kReferencesWidth, menu.contentHeight());
	AdjustWindowRectEx(&size, style, FALSE, ex);
	RECT bounds = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
	if (owner)
		GetWindowRect(owner, &bounds);
	const int width = size.right - size.left, height = size.bottom - size.top;
	int x = (bounds.left + bounds.right - width) / 2, y = (bounds.top + bounds.bottom - height) / 2;
	if (monitor.rcWork.right > monitor.rcWork.left) {
		x = std::clamp<LONG>(x, monitor.rcWork.left, std::max(monitor.rcWork.left, monitor.rcWork.right - width));
		// Leave room for both expandable sections from the start. Otherwise
		// opening Additional Options can shift the button away from the mouse
		// before the second click even arrives.
		const LONG fullHeight = menu.rect(0, 0, kReferencesWidth,
			kReferencesHeight + kReferenceExtraHeight + kReferenceAdvancedRow).bottom +
			height - menu.rect(0, 0, kReferencesWidth, menu.contentHeight()).bottom;
		y = std::clamp<LONG>(y, monitor.rcWork.top, std::max(monitor.rcWork.top, monitor.rcWork.bottom - fullHeight));
	}
	HWND window = CreateWindowExW(ex, className, L"Jef", style, x, y, width, height, owner, nullptr, instance, &menu);
	if (!window)
		return 0;
	gLoadImagesOpen = true;
	const auto font = [&](int px) {
		return CreateFontW(-std::lround(px * menu.scale), 0, 0, 0, FW_NORMAL, 0, 0, 0,
			DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
	};
	menu.font = font(15);
	menu.small = font(12);
	menu.heading = font(19);
	const int quickOrder[] = {0, 1, 3, 2, 4, 5};
	for (int i = 0; i < kAxisViewCount; ++i)
		CreateReferenceButton(window, kReferencesViewButton + quickOrder[i], L"", menu.rect(14 + (i % 3) * 246, 42 + (i / 3) * 48, 240, 43));
	CreateReferenceButton(window, kReferencesMore, L"Additional Options", menu.rect(14, 136, kReferencesContentW, 30));
	if (menu.additional)
		EnsureAdditionalViews(window, menu);
	for (int i = 0; i < kReferencesPerView; ++i)
		CreateReferenceButton(window, kReferencesImageButton + i, std::to_wstring(i + 1).c_str(), {});
	CreateReferenceButton(window, kReferencesAdd, L"+ Add Images", {});
	CreateReferenceButton(window, kReferencesRemove, L"Remove", {});
	CreateReferenceButton(window, kReferencesFitAll, L"Auto Fit All", {});
	CreateReferenceButton(window, kReferencesAdvanced, L"Advanced Settings", {});
	CreateReferenceButton(window, kReferencesSubject, L"Subject Mask", {}, false);
	CreateReferenceButton(window, kReferencesResetSubject, L"Reset Mask", {}, false);
	CreateReferenceButton(window, kReferencesMatchPoint, L"Match Point", {}, false);
	PositionReferenceActions(window, menu);
	RefreshReferenceMenu(window, menu);
	DarkJefCaption(window);
	RunJefModal(window, owner, menu.view < kAxisViewCount ? GetDlgItem(window, kReferencesViewButton + menu.view) : menu.atlasWindow, menu.closing);
	gLoadImagesOpen = false;
	if (menu.guidedFit) {
		gFitPointArmed = true;
		std::string note = "Click the matching point on the sculpt in the ";
		note += kSnapViews[menu.view].name;
		note += " view. Esc cancels.";
		RSStatus(note.data(), 10000, nullptr, 0, nullptr, 0, nullptr);
	}
	DeleteObject(menu.font);
	DeleteObject(menu.small);
	DeleteObject(menu.heading);
	return menu.fitAll ? 2 : menu.addedView ? 1 : 0;
}


// ---------------------------------------------------------------------------
// Compatibility Check: whether everything Jef reads in ZBrush was found in
// this ZBrush's code and reads as expected, each row Passed (green) or
// Failed (red), in a window of its own (About's Compatibility Check button).
// Each ZBrush version is checked once by itself per Jef build, as soon as its
// document reads (CompatAutoSoon); the window shows then only if something
// failed, and that ZBrush is not checked by itself again until Jef updates.
// ---------------------------------------------------------------------------
struct CompatRow {
	std::wstring name, why;  // why: what fails with it (failed rows), or why it wasn't checked
	bool ok;
	bool skipped = false;    // nothing to check now (ok, shown "Not checked")
};

// The line compat_checked.txt records: the ZBrush file version and Jef's
// build, so a new Jef build is checked once again in each ZBrush.
static std::string CompatRecordKey() { return zbn::S().version + " build " + std::to_string(kDllBuild); }

// Whether ZBrush has a camera now. Read from 2023.1.1 with no model in Edit
// mode: position exactly 0, 0, 0 and scale exactly 1, 1, 1, the matrix
// whatever was there before; with one (DemoSoldier): position 561, 423.1,
// scale 192 each, the matrix a rotation with rows 192 long. From 2022.0.6
// with nothing loaded: the matrix ZBrush starts with, axis-aligned with rows
// of different lengths (64, 64, 12.8), so not a rotation; a real camera's
// rows are always one length, so such a matrix is never one.
static bool CompatCameraSet()
{
	float p[3] = {}, sc[3] = {}, m[9] = {};
	const uintptr_t doc = zbn::Doc();
	const zbn::State& s = zbn::S();
	if (!doc || !zbn::Get(doc + s.oCamPos, p) || !zbn::Get(doc + s.oCamScale, sc))
		return false;
	if (p[0] == 0 && p[1] == 0 && p[2] == 0 && sc[0] == 1 && sc[1] == 1 && sc[2] == 1)
		return false;
	if (zbn::Get(doc + s.CamRot(), m) && m[1] == 0 && m[2] == 0 && m[3] == 0 && m[5] == 0 && m[6] == 0 && m[7] == 0 &&
		!(m[0] == m[4] && m[4] == m[8] && m[0] != 0))
		return false;  // ZBrush's starting matrix, untouched, or all zero
	return true;
}

// Whether a model is in Edit mode, by ZBrush's own switch (Transform:Edit, as
// the script reads it; on: its flags' bit 0): 1 on, 0 off, -1 can't be told
// (not ZBrush's UI thread, whose item lookup is not thread-safe, or the
// switch not found or read).
static int CompatEditMode()
{
	if (!gZBrushWnd)
		EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&gZBrushWnd));
	if (!gZBrushWnd || GetWindowThreadProcessId(gZBrushWnd, nullptr) != GetCurrentThreadId())
		return -1;
	const zbn::State& s = zbn::S();
	const uintptr_t item = SafeHotkeyItem("Transform:Edit");
	uint8_t flags = 0;
	if (!item || !s.oItemFlags || !zbn::Get(item + s.oItemFlags, flags))
		return -1;
	return flags & 1;
}

// A model in Edit mode: ZBrush's Edit switch, else (it can't be told) whether
// the camera looks set.
static bool CompatModelInEdit()
{
	const int e = CompatEditMode();
	return e >= 0 ? e == 1 : CompatCameraSet();
}

static std::vector<CompatRow> CompatRun()
{
	zbn::Resolve();  // done as ZBrush starts; a document set up since reads now
	const zbn::State& s = zbn::S();
	std::vector<CompatRow> rows;
	std::string diag;  // what the value checks read, for the log
	auto add = [&](const wchar_t* name, bool ok, const wchar_t* why) { rows.push_back({name, ok ? L"" : why, ok}); };
	// Found in this ZBrush's code.
	add(L"Document", s.docGlobal != 0, L"Not found: the overlay and Auto Fit can't run");
	add(L"Window image", s.winGlobal != 0, L"Not found: the overlay can't draw");
	add(L"Perspective setting", s.projGlobal != 0, L"Not found: the overlay can't follow Persp");
	add(L"View and camera", s.oDocView && s.oCamPos && s.oCamScale, L"Not found: the overlay can't follow the camera");
	add(L"Canvas image", s.oDocComposite != 0, L"Not found: the overlay can't key the model");
	add(L"Layers", s.oLayers && s.oLayerCur, L"Not found: finished frames can't be told apart");
	add(L"Thumbnail View", s.uiGlobal && s.thumbShowAt && s.thumbSizeAt && (s.thumbImgGlobal || s.thumbImgInView),
		L"Not found: the overlay may cover the Thumbnail View");
	add(L"Lightbox", s.thumbOffGlobal != 0, L"Not found: the overlay may cover the Lightbox");
	add(L"Tooltips", s.tooltipGlobal != 0, L"Not found: the overlay may cover ZBrush's tooltips");
	add(L"ZBrush button locations", s.findItemFn && s.tooltipGlobal && s.itemLayoutFound && s.windowLayoutFound &&
		s.oFirstChild && s.oNextSibling && s.oImgSize && s.oImgRect,
		L"Layout data unavailable. Jef will show the command without a screen location.");
	add(L"Custom menu names", s.popupMgrGlobal && s.oPaletteCount && s.oPaletteList && s.oItemTitle && s.cmdTextAt,
		L"Menu names unavailable. Jef will omit unverified menu paths.");
	add(L"Mode shortcut hover", s.pointerGlobal && s.pointerEventFn && s.oPointerPosition && s.oPointerCapture &&
		s.pointerMoveEvent && zbn::CanHookScriptPointer(s.scriptPointerFn),
		L"Not found: mode shortcuts may highlight a ZBrush toolbar button");
	add(L"Menu bar", s.menuBarGlobal && s.layoutFn, L"Not found: the JEF menu may show at the end of the bar");
	add(L"Menus dropped down", s.popupMgrGlobal && s.popupOpenFn && s.popupCloseFn, L"Not found: open menus aren't closed by a click on the board");
	add(L"Pressing ZBrush's buttons", s.ipressFn && s.findItemFn && s.iunpressFn && s.cmdPtrAt, L"Not found: Jef can't press ZBrush's buttons");
	add(L"Hotkeys", s.hotkeyUserGlobal && s.hotkeyStdGlobal && s.hotkeyOwnerFn && s.itemPathFn && s.oDocBusy && s.oItemKey,
		L"Not found: Jef's hotkeys and taken-key warnings can't work");
	add(L"Typing in ZBrush", s.keyAssignGlobal && s.keyFocusGlobal && s.keyPopupGlobal && s.keyPopupWantsFn && s.popupLayoutFound,
		L"Not found: Jef leaves every key to ZBrush");
	add(L"Screensaver", s.idleBusyGlobal != 0, L"Not found: the board may freeze while ZBrush's screensaver runs");
	// Read as ZBrush runs.
	zbn::Img img;
	zbn::ViewMap v;
	add(L"Reads the canvas and its view", zbn::Doc() && zbn::View(v), L"Doesn't read as expected: the overlay can't run");
	add(L"Reads the window image", zbn::Window(img), L"Doesn't read as expected: the overlay can't draw");
	add(L"Reads the canvas depth", zbn::Depth(img), L"Doesn't read as expected: the overlay can't key the model");
	if (!s.imageLayoutFound && s.oImgSize)
		rows.push_back({L"Native image field discovery", L"Using a historical layout. Canvas and window reads are checked separately.", true, true});
	else
		add(L"Native image field discovery", s.imageLayoutFound, L"The image layout could not be resolved.");
	if (!s.viewLayoutFound)
		rows.push_back({L"Native view field discovery", L"Using a historical layout. The canvas and view read is checked separately.", true, true});
	else
		add(L"Native view field discovery", true, L"");
	// What is read makes sense together: a field that moved in a later ZBrush
	// still reads something, but not something that fits the rest.
	{
		// The canvas planes: the same size, the document's (as the overlay
		// needs them: NativeFrameNow).
		zbn::Img dep, sh;
		const bool viewOk = zbn::View(v);
		add(L"Canvas sizes agree", viewOk && zbn::Depth(dep) && zbn::Shaded(sh) && dep.w == sh.w && dep.h == sh.h &&
			fabs(dep.w - v.docW) <= 0.5 && fabs(dep.h - v.docH) <= 0.5,
			L"Don't agree: the overlay can't key the model");
		// The view's inner rectangle lies in ZBrush's window (not checked
		// while it's minimised). Its window is otherwise found as the
		// overlay starts, which may not have happened yet.
		if (!gZBrushWnd)
			EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&gZBrushWnd));
		RECT cr = {};
		const bool shown = gZBrushWnd && !IsIconic(gZBrushWnd) && GetClientRect(gZBrushWnd, &cr) && cr.right > 0 && cr.bottom > 0;
		add(L"Canvas place in the window", viewOk && (!shown || (v.vx0 >= -1 && v.vy0 >= -1 && v.vx1 <= cr.right + 1 && v.vy1 <= cr.bottom + 1)),
			L"Outside ZBrush's window: the overlay would be drawn in the wrong place");
		// The camera's matrix is a rotation (rows of one length, at right
		// angles), as Camera() checks.
		// With no model in Edit mode ZBrush has no camera: its matrix is all
		// zero, so there is nothing to check yet.
		double pos[3], sc[3], rot[9];
		float raw[9] = {};
		const uintptr_t doc = zbn::Doc();
		const bool rawRead = doc && zbn::Get(doc + s.CamRot(), raw);
		// A camera: a rotation (Camera()) whose rows are as long as the scale
		// (the stored matrix carries it: 2023.1.1 rows 192 long, scale 192).
		bool rowsFit = rawRead;
		for (int r = 0; r < 3 && rowsFit; ++r) {
			const double len = sqrt(double(raw[r * 3]) * raw[r * 3] + double(raw[r * 3 + 1]) * raw[r * 3 + 1] + double(raw[r * 3 + 2]) * raw[r * 3 + 2]);
			float scl[3] = {};
			rowsFit = zbn::Get(doc + s.oCamScale, scl) && scl[r] > 0 && fabs(len - scl[r]) <= 0.02 * scl[r];
		}
		// Whether there is a camera to check: ZBrush's Edit switch says, in
		// any version; only when it can't be told, whether the camera's
		// fields look like the empty ones (CompatCameraSet).
		const int edit = CompatEditMode();
		if (zbn::Camera(pos, sc, rot) && rowsFit)
			add(L"Camera reads as a camera", true, L"");
		else if (edit == 0 || (edit < 0 && rawRead && !CompatCameraSet()))
			rows.push_back({L"Camera reads as a camera", L"No model in Edit mode: check again with one", true, true});
		else
			add(L"Camera reads as a camera", false, L"Doesn't: the overlay can't follow the camera");
		diag += edit > 0 ? " edit: on;" : edit == 0 ? " edit: off;" : " edit: can't be told;";
		char cd[300];
		sprintf_s(cd, " camera: %s%.3g %.3g %.3g / %.3g %.3g %.3g / %.3g %.3g %.3g;", rawRead ? "" : "unread ", raw[0], raw[1], raw[2], raw[3], raw[4],
			raw[5], raw[6], raw[7], raw[8]);
		diag += cd;
		{
			float cp[3] = {}, cs[3] = {};
			const bool psRead = doc && zbn::Get(doc + s.oCamPos, cp) && zbn::Get(doc + s.oCamScale, cs);
			sprintf_s(cd, " camera position %s%.4g %.4g %.4g, scale %.4g %.4g %.4g;", psRead ? "" : "unread ", cp[0], cp[1], cp[2], cs[0], cs[1], cs[2]);
			diag += cd;
		}
		int top = 0;
		add(L"Menu bar place", zbn::MenuBarTop(top) && (!shown || top < cr.bottom), L"Not sane: the JEF menu and board may be placed wrong");
		// Check discovery and the live switch without changing the user's view.
		char perspectivePath[256] = {};
		const bool uiThread = gZBrushWnd && GetWindowThreadProcessId(gZBrushWnd, nullptr) == GetCurrentThreadId();
		const uintptr_t perspectiveItem = zbn::PerspectiveItem();
		const bool linked = uiThread && SafePerspectivePath(perspectivePath);
		add(L"Perspective command discovery", s.perspectiveItemAt && linked,
			L"The switch that controls the projection could not be resolved.");
		const int projection = ProjectionState();
		uint8_t flags = 0;
		const bool readsSwitch = perspectiveItem && s.oItemFlags && zbn::Get(perspectiveItem + s.oItemFlags, flags);
		add(L"Perspective switch state", readsSwitch && projection >= 0 && (flags & 1) == projection,
			L"The switch and the projection value could not be confirmed together.");
		char perspectiveDiag[380];
		sprintf_s(perspectiveDiag, " persp path %.180s; table offset 0x%x; projection %d; switch %d; set %d; restore %d;",
			perspectivePath, s.perspectiveItemAt, projection, readsSwitch ? (flags & 1) : -1, gPerspectiveSetCheck, gPerspectiveRestoreCheck);
		diag += perspectiveDiag;
		// Thumbnail View's Size (a slider value) and the Lightbox's fade (0 to
		// 1) and panel count.
		uintptr_t ui = 0, size = 0, lb = 0, c = 0;
		float sz = 0, fade = -1;
		int n = -1;
		add(L"Thumbnail View settings", s.uiGlobal && s.thumbSizeAt && zbn::Get(s.uiGlobal, ui) && ui && zbn::Get(ui + s.thumbSizeAt, size) && size &&
			zbn::Get(size + 32, sz) && sz >= 1 && sz <= 10000,
			L"Not sane: the overlay may cover the Thumbnail View");
		add(L"Lightbox state", s.thumbOffGlobal && zbn::Get(s.thumbOffGlobal, lb) && lb && zbn::Get(lb + 0x38, c) && c && zbn::Get(c + 0x70, fade) &&
			zbn::Get(c + 76, n) && fade >= 0 && fade <= 1 && n >= 0 && n <= 16,
			L"Not sane: the overlay may cover the Lightbox");
	}
	add(L"Watches project files", gZprWatch != 0, L"Boards and references don't follow ZBrush projects");
	add(L"Board and settings folders", jefstore::Prepare(jefstore::Home()), L"Can't be written: boards and settings aren't kept");
	if (FILE* f = OpenLog()) {
		fprintf(f, "%lu compatibility check, ZBrush %s:", GetTickCount(), s.version.c_str());
		for (const CompatRow& r : rows)
			fprintf(f, " %s %s;", Utf8(r.name).c_str(), r.skipped ? "not checked" : r.ok ? "passed" : "FAILED");
		fprintf(f, "%s%s\n", s.notes.c_str(), diag.c_str());
		fclose(f);
	}
	return rows;
}

static struct CompatDlg {
	std::vector<CompatRow> rows;
	int hover = -1;  // 1 Close
	bool done = false;
	double s = 1;
	int viewH = 0;   // the client's height (unscaled): at most the screen's
	int scroll = 0;  // how far the rows are scrolled (unscaled)
	bool dragging = false;  // the scroll bar's thumb is held
	int dragFrom = 0, dragScroll = 0;  // where the drag began: the pointer (client pixels), the scroll
	HFONT font = nullptr, bold = nullptr, big = nullptr, small = nullptr;
} gCk;

static const int kCkW = 520, kCkRow0 = 86, kCkRowH = 26, kCkWhyH = 16, kCkFoot = 62;
static RECT CkRect(int x, int y, int w, int h)
{
	const double s = gCk.s;
	return {static_cast<LONG>(x * s), static_cast<LONG>(y * s), static_cast<LONG>((x + w) * s), static_cast<LONG>((y + h) * s)};
}
static int CkRowsBottom()
{
	int y = kCkRow0;
	for (const CompatRow& r : gCk.rows)
		y += kCkRowH + (r.ok && !r.skipped ? 0 : kCkWhyH);
	return y;
}
// The rows scroll between the header and the Close button, which stay put.
static int CkRowsEnd() { return gCk.viewH - kCkFoot; }
static int CkMaxScroll() { return std::max(0, CkRowsBottom() - CkRowsEnd()); }
static RECT CkCloseRect() { return CkRect(kCkW - 140, CkRowsEnd() + 16, 120, 30); }

// The scroll bar (unscaled): its track, and its thumb's top and height.
// Clicked in a wider column than it is drawn, so it is easy to catch.
static const int kCkBarX = kCkW - 14, kCkBarW = 4, kCkBarHitX = kCkW - 22, kCkBarHitW = 20;
static void CkThumb(int& at, int& thumb)
{
	const int track = CkRowsEnd() - kCkRow0, total = std::max(1, CkRowsBottom() - kCkRow0), most = CkMaxScroll();
	thumb = std::min(track, std::max(24, track * track / total));
	at = kCkRow0 + (most ? (track - thumb) * gCk.scroll / most : 0);
}

static void CkScrollBy(HWND w, int by)
{
	const int to = std::clamp(gCk.scroll + by, 0, CkMaxScroll());
	if (to != gCk.scroll) {
		gCk.scroll = to;
		InvalidateRect(w, nullptr, FALSE);
	}
}

static void CkPaint(HWND w, HDC out)
{
	RECT cr;
	GetClientRect(w, &cr);
	HDC dc = CreateCompatibleDC(out);
	HBITMAP bmp = CreateCompatibleBitmap(out, cr.right, cr.bottom);
	HGDIOBJ oldBmp = SelectObject(dc, bmp);
	SetBkMode(dc, TRANSPARENT);
	const COLORREF bg = RGB(38, 38, 38), panel = RGB(48, 48, 48), text = RGB(222, 222, 222), dim = RGB(150, 150, 150),
		orange = RGB(236, 142, 36), green = RGB(90, 200, 110), red = RGB(235, 90, 80);
	HkFill(dc, cr, bg);
	const UINT left = DT_LEFT | DT_VCENTER | DT_SINGLELINE, right = DT_RIGHT | DT_VCENTER | DT_SINGLELINE, centre = DT_CENTER | DT_VCENTER | DT_SINGLELINE;
	int failed = 0, skipped = 0;
	for (const CompatRow& r : gCk.rows) {
		failed += !r.ok;
		skipped += r.skipped;
	}
	HkText(dc, L"Compatibility Check", CkRect(20, 14, 400, 32), gCk.big, orange, left);
	const std::wstring ver = Widen(zbn::S().version.c_str());
	const int checked = static_cast<int>(gCk.rows.size()) - skipped;
	std::wstring sum = failed ? std::to_wstring(failed) + L" of " + std::to_wstring(checked) + L" checks failed"
		: L"All " + std::to_wstring(checked) + L" checks passed";
	if (skipped)
		sum += L", " + std::to_wstring(skipped) + L" not checked";
	HkText(dc, L"ZBrush " + ver + L"  \x00B7  " + sum, CkRect(20, 48, kCkW - 40, 20), gCk.bold, failed ? red : green, left);
	HkFill(dc, CkRect(20, 76, kCkW - 40, 1), panel);
	const RECT area = CkRect(0, kCkRow0, kCkW, CkRowsEnd() - kCkRow0);
	IntersectClipRect(dc, area.left, area.top, area.right, area.bottom);
	int y = kCkRow0 - gCk.scroll;
	for (size_t i = 0; i < gCk.rows.size(); ++i) {
		const CompatRow& r = gCk.rows[i];
		const bool note = !r.ok || r.skipped;
		const int h = kCkRowH + (note ? kCkWhyH : 0);
		if (y + h <= kCkRow0 || y >= CkRowsEnd()) {
			y += h;
			continue;
		}
		if (i % 2)
			HkFill(dc, CkRect(20, y, kCkW - 40, h), RGB(43, 43, 43));
		HkText(dc, r.name, CkRect(30, y, 360, kCkRowH), gCk.font, text, left);
		HkText(dc, r.skipped ? L"Not checked" : r.ok ? L"Passed" : L"Failed", CkRect(kCkW - 130, y, 100, kCkRowH), gCk.bold,
			r.skipped ? dim : r.ok ? green : red, right);
		if (note)
			HkText(dc, r.why, CkRect(30, y + kCkRowH - 6, kCkW - 60, kCkWhyH), gCk.small, dim, left | DT_END_ELLIPSIS);
		y += h;
	}
	SelectClipRgn(dc, nullptr);
	// Where the rows are scrolled to, when they don't all fit.
	if (CkMaxScroll()) {
		int at = 0, thumb = 0;
		CkThumb(at, thumb);
		HkFill(dc, CkRect(kCkBarX, kCkRow0, kCkBarW, CkRowsEnd() - kCkRow0), panel);
		HkFill(dc, CkRect(kCkBarX, at, kCkBarW, thumb), gCk.dragging || gCk.hover == 2 ? RGB(170, 170, 170) : RGB(120, 120, 120));
	}
	HkFill(dc, CkRect(20, CkRowsEnd(), kCkW - 40, 1), panel);
	const RECT c = CkCloseRect();
	HkFill(dc, c, gCk.hover == 1 ? RGB(250, 160, 60) : orange);
	HkText(dc, L"Close", c, gCk.bold, RGB(20, 20, 20), centre);
	BitBlt(out, 0, 0, cr.right, cr.bottom, dc, 0, 0, SRCCOPY);
	SelectObject(dc, oldBmp);
	DeleteObject(bmp);
	DeleteDC(dc);
}

static LRESULT CALLBACK CkProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(w, &ps);
		CkPaint(w, dc);
		EndPaint(w, &ps);
		return 0;
	}
	case WM_ERASEBKGND:
		return 1;
	case WM_MOUSEMOVE: {
		const POINT p = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
		if (gCk.dragging) {
			// The thumb follows the pointer: its travel is the track less its
			// height, the whole scroll range.
			int at = 0, thumb = 0;
			CkThumb(at, thumb);
			const int travel = CkRowsEnd() - kCkRow0 - thumb;
			const double moved = (p.y - gCk.dragFrom) / gCk.s;
			if (travel > 0)
				CkScrollBy(w, gCk.dragScroll + static_cast<int>(moved * CkMaxScroll() / travel + (moved >= 0 ? 0.5 : -0.5)) - gCk.scroll);
			return 0;
		}
		const RECT c = CkCloseRect();
		int at = 0, thumb = 0;
		CkThumb(at, thumb);
		const RECT knob = CkRect(kCkBarHitX, at, kCkBarHitW, thumb);
		const int h = PtInRect(&c, p) ? 1 : CkMaxScroll() && PtInRect(&knob, p) ? 2 : -1;
		if (h != gCk.hover) {
			gCk.hover = h;
			InvalidateRect(w, nullptr, FALSE);
		}
		TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, w, 0};
		TrackMouseEvent(&t);
		return 0;
	}
	case WM_MOUSELEAVE:
		gCk.hover = -1;
		InvalidateRect(w, nullptr, FALSE);
		return 0;
	case WM_LBUTTONDOWN: {
		const POINT p = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
		const RECT c = CkCloseRect();
		if (PtInRect(&c, p)) {
			gCk.done = true;
			return 0;
		}
		// The scroll bar: the thumb is dragged; the track either side of it
		// pages toward the click, as Windows' scroll bars do.
		const RECT bar = CkRect(kCkBarHitX, kCkRow0, kCkBarHitW, CkRowsEnd() - kCkRow0);
		if (CkMaxScroll() && PtInRect(&bar, p)) {
			int at = 0, thumb = 0;
			CkThumb(at, thumb);
			const int y = static_cast<int>(p.y / gCk.s);
			if (y >= at && y < at + thumb) {
				gCk.dragging = true;
				gCk.dragFrom = p.y;
				gCk.dragScroll = gCk.scroll;
				SetCapture(w);
				InvalidateRect(w, nullptr, FALSE);
			} else
				CkScrollBy(w, (y < at ? -1 : 1) * (CkRowsEnd() - kCkRow0 - kCkRowH));
		}
		return 0;
	}
	case WM_LBUTTONUP:
		if (gCk.dragging)
			ReleaseCapture();
		return 0;
	case WM_CAPTURECHANGED:
		if (gCk.dragging) {
			gCk.dragging = false;
			InvalidateRect(w, nullptr, FALSE);
		}
		return 0;
	case WM_MOUSEWHEEL:
		// Three rows a notch, as Windows scrolls lines.
		CkScrollBy(w, -GET_WHEEL_DELTA_WPARAM(wp) * kCkRowH * 3 / WHEEL_DELTA);
		return 0;
	case WM_KEYDOWN:
		if (wp == VK_ESCAPE || wp == VK_RETURN)
			gCk.done = true;
		else if (wp == VK_UP || wp == VK_DOWN)
			CkScrollBy(w, wp == VK_UP ? -kCkRowH : kCkRowH);
		else if (wp == VK_PRIOR || wp == VK_NEXT)
			CkScrollBy(w, (wp == VK_PRIOR ? -1 : 1) * (CkRowsEnd() - kCkRow0 - kCkRowH));
		else if (wp == VK_HOME || wp == VK_END)
			CkScrollBy(w, wp == VK_HOME ? -gCk.scroll : CkMaxScroll());
		return 0;
	case WM_CLOSE:
		gCk.done = true;
		return 0;
	}
	return DefWindowProcW(w, msg, wp, lp);
}

// The check's window over owner (ZBrush's, or About's), until closed.
static void CompatShow(HWND owner, const std::vector<CompatRow>& rows)
{
	static bool open = false;
	if (open)
		return;
	open = true;
	gCk.rows = rows;
	gCk.hover = -1;
	gCk.done = false;
	HDC sdc = GetDC(nullptr);
	gCk.s = GetDeviceCaps(sdc, LOGPIXELSY) / 96.0;
	ReleaseDC(nullptr, sdc);
	auto mk = [](int px, int weight) {
		return CreateFontW(-static_cast<int>(px * gCk.s), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
	};
	gCk.font = mk(14, FW_NORMAL);
	gCk.bold = mk(14, FW_SEMIBOLD);
	gCk.big = mk(22, FW_SEMIBOLD);
	gCk.small = mk(12, FW_NORMAL);
	HINSTANCE inst = reinterpret_cast<HINSTANCE>(&__ImageBase);
	static bool registered = false;
	if (!registered) {
		WNDCLASSEXW wc = {sizeof wc};
		wc.lpfnWndProc = CkProc;
		wc.hInstance = inst;
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
		wc.lpszClassName = L"JefCompat";
		registered = RegisterClassExW(&wc) != 0;
	}
	const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU, ex = WS_EX_DLGMODALFRAME;
	RECT o = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
	if (owner)
		GetWindowRect(owner, &o);
	// As tall as the rows need, but no taller than the screen it shows on
	// (its work area: not under the taskbar); the rows scroll in what's left.
	MONITORINFO mi = {sizeof mi};
	RECT work = o;
	if (GetMonitorInfoW(owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi))
		work = mi.rcWork;
	RECT frame = {0, 0, 0, 0};
	AdjustWindowRectEx(&frame, style, FALSE, ex);
	const int fitH = static_cast<int>((work.bottom - work.top - (frame.bottom - frame.top)) / gCk.s);
	gCk.viewH = std::max(kCkRow0 + kCkRowH * 3 + kCkFoot, std::min(CkRowsBottom() + kCkFoot, fitH));
	gCk.scroll = 0;
	gCk.dragging = false;
	RECT r = {0, 0, static_cast<LONG>(kCkW * gCk.s), static_cast<LONG>(gCk.viewH * gCk.s)};
	AdjustWindowRectEx(&r, style, FALSE, ex);
	const int ww = r.right - r.left, wh = r.bottom - r.top;
	const int top = std::clamp<int>((o.top + o.bottom - wh) / 2, work.top, std::max<int>(work.top, work.bottom - wh));
	HWND w = CreateWindowExW(ex, L"JefCompat", L"Jef: Compatibility Check", style, (o.left + o.right - ww) / 2, top,
		ww, wh, owner, nullptr, inst, nullptr);
	if (w) {
		if (HMODULE dwm = LoadLibraryW(L"dwmapi.dll")) {
			using SetAttr = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
			if (auto set = reinterpret_cast<SetAttr>(GetProcAddress(dwm, "DwmSetWindowAttribute"))) {
				const BOOL on = TRUE;
				set(w, 20, &on, sizeof on);  // DWMWA_USE_IMMERSIVE_DARK_MODE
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
		while (!gCk.done) {
			const BOOL got = GetMessageW(&m, nullptr, 0, 0);
			if (got <= 0) {
				quit = got == 0;
				break;
			}
			TranslateMessage(&m);
			DispatchMessageW(&m);
		}
		if (owner) {
			EnableWindow(owner, TRUE);
			SetForegroundWindow(owner);
		}
		DestroyWindow(w);
		if (quit)
			PostQuitMessage(static_cast<int>(m.wParam));
	}
	for (HFONT* f : {&gCk.font, &gCk.bold, &gCk.big, &gCk.small}) {
		DeleteObject(*f);
		*f = nullptr;
	}
	open = false;
}

// About's Compatibility Check button: checks now and shows the result.
static void CompatShowNow(HWND owner) { CompatShow(owner, CompatRun()); }

// As ZBrush starts (its UI thread): a ZBrush version not checked before with
// this Jef build (compat_checked.txt in the shared folder, CompatRecordKey a
// line), is checked once its document reads (or after a minute, whatever
// reads then); the window shows only if something failed. A row not checked
// then (no model in Edit mode, by ZBrush's Edit switch) is checked again once
// one is, in that session.
static void CompatAutoSoon()
{
	const std::string ver = CompatRecordKey();
	const std::wstring record = jefstore::Settings() + L"compat_checked.txt";
	if (FILE* f = jefstore::OpenRead(record)) {
		char line[128];
		bool seen = false;
		while (!seen && fgets(line, sizeof line, f)) {
			line[strcspn(line, "\r\n")] = 0;
			seen = ver == line;
		}
		fclose(f);
		if (seen)
			return;
	}
	static UINT_PTR timer = 0;
	static int tries = 0;
	if (timer)
		return;
	timer = SetTimer(nullptr, 0, 2000, [](HWND, UINT, UINT_PTR id, DWORD) {
		zbn::ViewMap v;
		if (++tries < 30 && !(zbn::Resolve() && zbn::Doc() && zbn::View(v)))
			return;
		KillTimer(nullptr, id);
		// Recorded first: never checked by itself again, whatever happens.
		const std::string version = CompatRecordKey();
		const std::wstring rec = jefstore::Settings() + L"compat_checked.txt";
		std::string previous;
		if (FILE* f = jefstore::OpenRead(rec)) {
			char line[256];
			while (fgets(line, sizeof line, f)) previous += line;
			fclose(f);
		}
		jefstore::WriteFileSafe(rec, [&](FILE* f) { fprintf(f, "%s%s\n", previous.c_str(), version.c_str()); });
		const std::vector<CompatRow> rows = CompatRun();
		const bool failed = std::any_of(rows.begin(), rows.end(), [](const CompatRow& r) { return !r.ok; });
		ProjectLog(failed ? "compatibility check (first start in this ZBrush): something failed, shown" :
			"compatibility check (first start in this ZBrush): everything passed", L"");
		if (failed) {
			HWND zb = gZBrushWnd;
			if (!zb)
				EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&zb));
			CompatShow(zb, rows);
			return;
		}
		// Something not checked (no model in Edit mode yet): checked again,
		// in this ZBrush session only, once there is one.
		if (std::any_of(rows.begin(), rows.end(), [](const CompatRow& r) { return r.skipped; }))
			SetTimer(nullptr, 0, 2000, [](HWND, UINT, UINT_PTR id, DWORD) {
				// Edit on for two ticks running: the camera set up by then.
				static bool wasOn = false;
				const bool on = CompatModelInEdit();
				const bool ready = on && wasOn;
				wasOn = on;
				if (!ready)
					return;
				KillTimer(nullptr, id);
				const std::vector<CompatRow> again = CompatRun();
				const bool bad = std::any_of(again.begin(), again.end(), [](const CompatRow& r) { return !r.ok; });
				ProjectLog(bad ? "compatibility check (first model in Edit mode): something failed, shown"
							   : "compatibility check (first model in Edit mode): everything passed", L"");
				if (bad) {
					HWND zb = gZBrushWnd;
					if (!zb)
						EnumWindows(FindZBrushWindow, reinterpret_cast<LPARAM>(&zb));
					CompatShow(zb, again);
				}
			});
	});
}

// "show build c0 .. c9": the window; returns 1 + the number of hotkeys
// changed. "get i": row i's code after it. "saved i": row i from
// hotkeys.txt, or -1. "default i": the built-in binding.
ZFUNC RSHotkeys(char* text, double, char*, int, char*, int, char**)
{
	char mode[16] = {};
	int n = 0;
	if (!text || sscanf(text, "%15s%n", mode, &n) != 1)
		return -1;
	const char* rest = text + n;
	if (!strcmp(mode, "get") || !strcmp(mode, "saved") || !strcmp(mode, "default") || !strcmp(mode, "effective")) {
		const int i = atoi(rest);
		if (i < 0 || i >= kHotkeyCount)
			return -1;
		if (!strcmp(mode, "default"))
			return static_cast<float>(kHotkeyDefaults[i]);
		if (!strcmp(mode, "effective"))
			return static_cast<float>(JefHotkeyCode(i));
		// For ZBrush's ISetHotkey: a two-key hotkey is none to ZBrush (it
		// cannot hold one; Jef's key hook runs it).
		if (!strcmp(mode, "get"))
			return static_cast<float>(gHk.code[i] > 0xFFFF ? 0 : gHk.code[i]);
		// -1: none set in About + Hotkeys (the script then keeps ZBrush's,
		// or gives Jef's default). Not a two-key one (build 335 took -1 for
		// one, and cleared Switch Mode's K in ZBrush).
		int saved[kHotkeyCount];
		return HotkeyLoad(saved) ? static_cast<float>(saved[i] > 0xFFFF ? 0 : saved[i]) : -1.0f;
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
	// Two-key hotkeys are none to ZBrush (which the script reads these from):
	// from hotkeys.txt.
	int saved[kHotkeyCount];
	if (HotkeyLoad(saved))
		for (int i = 0; i < kHotkeyCount; ++i)
			if (!gHk.code[i] && saved[i] > 0xFFFF)
				gHk.code[i] = saved[i];
	memcpy(gHk.start, gHk.code, sizeof gHk.code);
	gHk.capture = gHk.pending = gHk.hover = -1;
	gHk.heldVk = gHk.lastKeyVk = gHk.pendingVk = 0;
	gHk.done = false;
	gHk.note.clear();
	gHk.error.clear();
	zbn::Resolve();  // done as ZBrush starts; here in case it was not
	for (std::wstring& t : gHk.taken)
		t.clear();
	HkCheckTaken();
	LogSpareKeys();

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
	DarkJefCaption(w);
	BeginJefModal(owner);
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
	EndJefModal(w, owner);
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
	if (FILE* f = OpenLog()) {
		fprintf(f, "%lu %s\n", GetTickCount(), line);
		fclose(f);
	}
	return static_cast<float>(1 + changed);
}

// ---------------------------------------------------------------------------
// Board Mode's window: the board in a window of its own, owned by ZBrush so
// it stays just above it. Minimised, it covers the panel's strip from the
// panel's inner edge to the side of ZBrush's window, its whole height (the
// menus beside and above the canvas too); widescreen (J at first), ZBrush's
// whole window. It never takes the keyboard (WS_EX_NOACTIVATE), so ZBrush's
// hotkeys still work. Made and run on ZBrush's UI thread, as the panel is
// (LevelsFor's cache is that thread's). A bar along the bottom always shows
// the hotkeys (widescreen and Switch Mode), with Add Images and Edit under
// them, as the JEF menu may be under the window.
// ---------------------------------------------------------------------------
static const int kBoardBar = kBoardBarHeight, kBoardRow = 32;  // the bar: the hotkeys' row over the buttons'
static Buffer32 gBoardBuf;
enum { kBoardBtnAdd = 1, kBoardBtnEdit, kBoardBtnSave, kBoardBtnLoad, kBoardBtnWide, kBoardBtnSaveAs, kBoardBtnNew, kBoardBtnClear };

// The bar's buttons, left to right, and their widths at full size. Undo is
// Ctrl+Z over the board, no button.
static const int kBoardBtnOrder[] = {kBoardBtnNew, kBoardBtnAdd, kBoardBtnEdit, kBoardBtnClear, kBoardBtnSave, kBoardBtnSaveAs, kBoardBtnLoad, kBoardBtnWide};
static const int kBoardBtnWidth[] = {64, 116, 64, 70, 70, 90, 110, 100};
static const int kBoardBtnGap = 8;

// A bar button in a window w x h: from the left minimised, centred under
// the hotkeys when the board fills ZBrush's window; all narrower, evenly,
// when the window is too narrow for them.
static RECT BoardButton(int which, int w, int h)
{
	const LONG y0 = h - kBoardRow - 6, y1 = h - 8;
	const int n = static_cast<int>(sizeof kBoardBtnOrder / sizeof kBoardBtnOrder[0]);
	double total = kBoardBtnGap * (n - 1.0);
	for (int i = 0; i < n; ++i)
		total += kBoardBtnWidth[i];
	const double k = std::min(1.0, std::max(0.3, (w - 24.0) / total));
	double x = gBoardWide ? std::max(12.0, (w - total * k) / 2) : 12.0;
	for (int i = 0; i < n; ++i) {
		const double bw = kBoardBtnWidth[i] * k;
		if (kBoardBtnOrder[i] == which)
			return RECT{static_cast<LONG>(x + 0.5), y0, static_cast<LONG>(x + bw + 0.5), y1};
		x += bw + kBoardBtnGap * k;
	}
	return RECT{0, y0, 0, y1};
}

// Append a hint only while that Jef action has a binding.
static void AppendBoardHotkey(std::wstring& hints, int row, const wchar_t* action)
{
	const int code = JefHotkeyCode(row);
	if (code > 0)
		hints += HotkeyText(code) + L"  " + action + L"      ";
}

// Where the window goes, in screen pixels: ZBrush's client area below its
// title bar (from the menu bar's top down: the minimise, maximise and close
// buttons stay ZBrush's) in widescreen, else the panel's strip, as tall.
// Worked out in ZBrush's window pixels and put on screen where the window is
// now, so it keeps up while the window moves. False while ZBrush is
// minimised or the canvas is not known yet.
static bool BoardTarget(RECT& out)
{
	RECT r;
	if (!gZBrushWnd || IsIconic(gZBrushWnd) || !GetClientRect(gZBrushWnd, &r))
		return false;
	int top = 0;
	if (zbn::MenuBarTop(top) && top < r.bottom)
		r.top = top;
	EnterCriticalSection(&gOverlayLock);
	const OverlayState st = gOverlay;
	const bool wide = gBoardWide;
	LeaveCriticalSection(&gOverlayLock);
	if (!wide) {
		if (st.pixelsPerDoc <= 0)
			return false;
		int px, py, pw, ph;
		PanelRect(static_cast<int>(st.docW * st.pixelsPerDoc + 0.5), static_cast<int>(st.docH * st.pixelsPerDoc + 0.5), px, py, pw, ph);
		// The strip out to the window's edge on its side. ZBrush's open menus
		// and its tooltip are cut out of it (BoardPlace).
		const LONG x0 = static_cast<LONG>(floor(st.clientX + px + 0.5)), x1 = x0 + pw;
		if (gPanelLeft)
			r.right = std::min(r.right, x1);
		else
			r.left = std::max(r.left, x0);
	}
	POINT a = {r.left, r.top}, b = {r.right, r.bottom};
	ClientToScreen(gZBrushWnd, &a);
	ClientToScreen(gZBrushWnd, &b);
	out = {a.x, a.y, b.x, b.y};
	return out.right - out.left > 50 && out.bottom - out.top > kBoardBar + 50;
}

// The board's window is a layered window, drawn with UpdateLayeredWindow,
// which sets its place, size and picture in one step: never a frame of it at
// a new size with the old picture (the flicker on widescreen, builds
// 322-323, which resized and then painted). gBoardPaintLock keeps ZBrush's
// thread and the board's zoom thread from drawing at once; it is never
// waited for with gOverlayLock wanted after. gBoardHoles (window pixels,
// under gBoardPaintLock): what is cut out of the board (ZBrush's open menus
// and tooltip), drawn clear, so they show and take their clicks.
static CRITICAL_SECTION gBoardPaintLock;
static struct BoardPaintLockInit {
	BoardPaintLockInit() { InitializeCriticalSection(&gBoardPaintLock); }
} gBoardPaintLockInit;
static std::vector<RECT> gBoardHoles;
static void BoardRender(HWND wnd, bool timedFrame, const RECT* at = nullptr);

// moveOnly: only where it goes (called while ZBrush's window moves, inside
// ZBrush's own SetWindowPos); else its order and cut-outs too.
static void BoardPlace(HWND wnd, bool moveOnly = false)
{
	RECT t, cur;
	if (!BoardTarget(t)) {
		ShowWindow(wnd, SW_HIDE);
		return;
	}
	GetWindowRect(wnd, &cur);
	const bool shown = IsWindowVisible(wnd) != 0;
	const bool resized = cur.right - cur.left != t.right - t.left || cur.bottom - cur.top != t.bottom - t.top;
	if (!shown || resized) {
		// Drawn at its new place and size in one step, then shown.
		BoardRender(wnd, false, &t);
		if (!shown)
			ShowWindow(wnd, SW_SHOWNA);
	} else if (!EqualRect(&cur, &t)) {
		// Only moved: its picture goes with it.
		SetWindowPos(wnd, nullptr, t.left, t.top, 0, 0, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE);
	}
	if (moveOnly)
		return;
	// Under the process's other windows over ZBrush's (dialogs, Jef's own):
	// just below the lowest of them that is over its main window.
	struct Find {
		HWND board, main, lowest;
		DWORD pid;
	} f{wnd, gZBrushWnd, nullptr, GetCurrentProcessId()};
	EnumWindows(
		[](HWND h, LPARAM lp) -> BOOL {
			Find& f = *reinterpret_cast<Find*>(lp);
			if (h == f.main)
				return FALSE;  // top first: the rest are under ZBrush
			// Not an always-on-top one (Jef's status line): under it the
			// board would be always on top too (build 313-315).
			DWORD pid = 0;
			GetWindowThreadProcessId(h, &pid);
			if (h != f.board && pid == f.pid && IsWindowVisible(h) && !(GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST))
				f.lowest = h;
			return TRUE;
		},
		reinterpret_cast<LPARAM>(&f));
	if (f.lowest && GetWindow(f.lowest, GW_HWNDNEXT) != wnd) {
		SetWindowPos(wnd, f.lowest, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		static HWND logged = nullptr;
		if (logged != f.lowest) {
			logged = f.lowest;
			wchar_t cls[64] = {0};
			GetClassNameW(f.lowest, cls, 64);
			ProjectLog("board window: put under zbrush's window of class", cls);
		}
	}
	// ZBrush draws its tooltip and the menus open from its menu bar in its
	// main window, under this one (build 313's log: no ZBrush window to go
	// under): each cut out of the board while it shows, by its own
	// rectangle read from ZBrush.
	std::vector<RECT> holes;
	auto cut = [&](int x0, int y0, int x1, int y1) {
		POINT a = {x0, y0}, b = {x1, y1};
		ClientToScreen(gZBrushWnd, &a);
		ClientToScreen(gZBrushWnd, &b);
		const RECT h = {a.x - t.left, a.y - t.top, b.x - t.left, b.y - t.top};
		if (h.right > 0 && h.bottom > 0 && h.left < t.right - t.left && h.top < t.bottom - t.top)
			holes.push_back(h);
	};
	zbn::MenuRect menus[16];
	const int nMenus = zbn::OpenMenus(menus, 16);
	for (int i = 0; i < nMenus; ++i)
		cut(menus[i].x0, menus[i].y0, menus[i].x1, menus[i].y1);
	// The tooltip only while the cursor is over ZBrush (off the board, or
	// in an open menu cut out of it): ZBrush hides its tooltip only on the
	// cursor's moves in its own window, so with the cursor over the board it
	// stays "shown" in ZBrush (build 325's log: a stale one kept cut out
	// through widescreen and back, ZBrush's other drawing showing there).
	POINT cursor = {};
	bool overZBrush = GetCursorPos(&cursor) && !PtInRect(&t, cursor);
	for (const RECT& h : holes)
		overZBrush = overZBrush || (cursor.x >= t.left + h.left && cursor.x < t.left + h.right && cursor.y >= t.top + h.top && cursor.y < t.top + h.bottom);
	int tx0, ty0, tx1, ty1;
	if (overZBrush && zbn::Tooltip(tx0, ty0, tx1, ty1))
		cut(tx0, ty0, tx1, ty1);
	// The open menus as read, logged when they change (to check the reading).
	static std::string lastMenus = "-";
	std::string menusNow;
	for (int i = 0; i < nMenus; ++i) {
		char m[96];
		sprintf_s(m, " [%d %d %d %d]", menus[i].x0, menus[i].y0, menus[i].x1, menus[i].y1);
		menusNow += m;
	}
	if (menusNow != lastMenus) {
		lastMenus = menusNow;
		ProjectLog(("board window: zbrush menus open:" + (menusNow.empty() ? std::string(" none") : menusNow)).c_str(), L"");
	}
	EnterCriticalSection(&gBoardPaintLock);
	bool same = holes.size() == gBoardHoles.size();
	for (size_t i = 0; same && i < holes.size(); ++i)
		same = EqualRect(&holes[i], &gBoardHoles[i]) != 0;
	if (!same)
		gBoardHoles = holes;
	LeaveCriticalSection(&gBoardPaintLock);
	if (!same) {
		// Logged, to check what is cut out against what shows.
		char line[512];
		int at = sprintf_s(line, "board window: %ld %ld %ld %ld, cut out (window pixels; menus first, then the tooltip if any; %d menus):", t.left, t.top, t.right, t.bottom,
			nMenus);
		for (size_t i = 0; i < holes.size() && at > 0 && at < 440; ++i)
			at += sprintf_s(line + at, sizeof line - at, " [%ld %ld %ld %ld]", holes[i].left, holes[i].top, holes[i].right, holes[i].bottom);
		ProjectLog(holes.empty() ? "board window: nothing cut out" : line, L"");
		BoardRender(wnd, false);
	}
}

// Widescreen on or off. Caller holds gOverlayLock, on ZBrush's UI thread.
// The images stay where they are on screen: the board opens out round them
// (its pan is from the window's top left, which moves), rather than jumping
// with the window's corner.
// The pan is moved before the window, which is then drawn at its new place
// and size in one step (BoardPlace).
static void BoardSetWide(bool wide)
{
	gBoardWide = wide;
	if (gBoardWnd) {
		RECT before = {}, after = {};
		if (IsWindowVisible(gBoardWnd) && GetWindowRect(gBoardWnd, &before) && BoardTarget(after)) {
			gBoardPanX += before.left - after.left;
			gBoardPanY += before.top - after.top;
			gBoardDrag = 0;
			BoardViewChanged();
		}
		BoardPlace(gBoardWnd);
		BoardRedraw();  // the bar's labels change even where the size does not
	}
}

// The board's window drawn, and put on screen with UpdateLayeredWindow at
// at (screen pixels; null: where the window is now), on ZBrush's thread or
// by the board's thread while it zooms.
static void BoardRender(HWND wnd, bool timedFrame, const RECT* at)
{
	RECT r;
	if (at)
		r = *at;
	else if (!GetWindowRect(wnd, &r))
		return;
	const int w = r.right - r.left, h = r.bottom - r.top;
	// A zoom burst's frames, for the log.
	struct Timed {
		double t0 = NowMs();
		bool on = false;
		~Timed()
		{
			BoardZoomTiming& t = gBoardZoomTiming;
			if (!on || !t.on)
				return;
			const double t1 = NowMs();
			if (!t.frames)
				t.firstFrame = t1;
			else
				t.maxGap = std::max(t.maxGap, t1 - t.lastFrame);
			t.lastFrame = t1;
			t.sumPaint += t1 - t0;
			t.maxPaint = std::max(t.maxPaint, t1 - t0);
			++t.frames;
		}
	} timed;
	timed.on = timedFrame;
	if (w <= 0 || h <= kBoardBar)
		return;
	EnterCriticalSection(&gOverlayLock);
	LoadBoard();
	const std::vector<BoardItem> board = gBoard;
	const double panX = gBoardPanX, panY = gBoardPanY, zoom = gBoardZoom;
	const bool edit = gBoardEdit, wide = gBoardWide;
	const BoardBarState bar = BoardBar();
	LeaveCriticalSection(&gOverlayLock);
	EnterCriticalSection(&gBoardPaintLock);
	if (gBoardBuf.Resize(w, h)) {
		std::vector<DrawOp> ops;
		FillOp(ops, 0, 0, w, h - kBoardBar, 0xFF181818u);
		BoardOps(ops, board, panX, panY, zoom, edit, 0, 0, w, h - kBoardBar);
		FillOp(ops, 0, h - kBoardBar, w, h, 0xFF242424u);
		FillOp(ops, 0, h - kBoardBar, w, h - kBoardBar + 1, 0xFF404040u);
		RunOps(gBoardBuf, ops);
		HDC b = gBoardBuf.dc;
		static HFONT font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
		HGDIOBJ old = SelectObject(b, font);
		SetBkMode(b, TRANSPARENT);
		// A button: lit (orange) while on, faint while it can do nothing.
		auto button = [&](int which, const wchar_t* label, bool lit, bool can = true) {
			RECT br = BoardButton(which, w, h);
			HBRUSH fill = CreateSolidBrush(lit ? RGB(232, 128, 32) : can ? RGB(64, 64, 64) : RGB(44, 44, 44));
			::FillRect(b, &br, fill);
			DeleteObject(fill);
			SetTextColor(b, lit ? RGB(24, 24, 24) : can ? RGB(235, 235, 235) : RGB(105, 105, 105));
			DrawTextW(b, label, -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
		};
		button(kBoardBtnNew, L"New", false);
		button(kBoardBtnAdd, L"Add Images", false);
		button(kBoardBtnEdit, L"Edit", edit);
		button(kBoardBtnClear, L"Clear", false, !board.empty());
		button(kBoardBtnSave, L"Save", false, bar.canSave);
		button(kBoardBtnSaveAs, L"Save As", false);
		button(kBoardBtnLoad, L"Load Board", false);
		button(kBoardBtnWide, wide ? L"Minimize" : L"Maximize", false);
		// The hotkeys' row, centred over the buttons: the board's name first
		// (a dot and "unsaved" in orange while it has changes not saved),
		// then the hotkeys.
		const RECT firstB = BoardButton(kBoardBtnOrder[0], w, h), lastB = BoardButton(kBoardBtnWide, w, h);
		const std::wstring tag = bar.changed ? L"\u25CF " + bar.name + L"  (unsaved)" : bar.name;
		std::wstring hint;
		AppendBoardHotkey(hint, kBoardWideHotkey, wide ? L"Minimize" : L"Maximize");
		AppendBoardHotkey(hint, kBoardSwitchHotkey, L"Switch Mode");
		hint += L"F  Fit All";
		SIZE tagSz = {}, hintSz = {};
		GetTextExtentPoint32W(b, tag.c_str(), static_cast<int>(tag.size()), &tagSz);
		GetTextExtentPoint32W(b, hint.c_str(), static_cast<int>(hint.size()), &hintSz);
		const int gap = 36;
		const LONG x0 = std::max<LONG>(8, (firstB.left + lastB.right) / 2 - (tagSz.cx + gap + hintSz.cx) / 2);
		RECT tagR = {x0, h - kBoardBar + 4, std::min<LONG>(x0 + tagSz.cx, w - 8), h - kBoardRow - 8};
		SetTextColor(b, bar.changed ? RGB(240, 150, 60) : RGB(150, 150, 150));
		DrawTextW(b, tag.c_str(), -1, &tagR, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
		RECT hintR = {tagR.right + gap, tagR.top, w - 8, tagR.bottom};
		SetTextColor(b, RGB(235, 235, 235));
		if (hintR.right > hintR.left)
			DrawTextW(b, hint.c_str(), -1, &hintR, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
		SelectObject(b, old);
		// Opaque all over (GDI's text leaves its pixels clear), the cut-outs
		// clear: they show what is under the board and take its clicks.
		GdiFlush();
		uint32_t* px = reinterpret_cast<uint32_t*>(gBoardBuf.bits);
		const size_t n = static_cast<size_t>(w) * h;
		for (size_t i = 0; i < n; ++i)
			px[i] |= 0xFF000000u;
		for (const RECT& c : gBoardHoles) {
			const int x0 = std::max<int>(0, c.left), x1 = std::min<int>(w, c.right), y0 = std::max<int>(0, c.top), y1 = std::min<int>(h, c.bottom);
			for (int y = y0; y < y1 && x0 < x1; ++y)
				memset(px + static_cast<size_t>(y) * w + x0, 0, static_cast<size_t>(x1 - x0) * 4);
		}
		// Its place only when asked to move it (ZBrush's thread): redrawn
		// where it is, nothing about the window changes, so Windows sends
		// ZBrush's thread nothing (the zoom thread draws here holding
		// gBoardPaintLock, which ZBrush's thread may be waiting for). The size
		// always: with none, UpdateLayeredWindow says it worked but keeps the
		// old picture (tested), which left a menu or tooltip's old cut-out
		// showing ZBrush through the board (builds 324-326).
		POINT pos = {r.left, r.top}, src = {0, 0};
		SIZE size = {w, h};
		BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
		HDC screen = GetDC(nullptr);
		if (!UpdateLayeredWindow(wnd, screen, at ? &pos : nullptr, &size, b, &src, 0, &blend, ULW_ALPHA)) {
			// Logged (a failed draw leaves the last picture up), a few times.
			static int logged = 0;
			if (logged < 20) {
				++logged;
				RECT now = {};
				GetWindowRect(wnd, &now);
				char line[200];
				sprintf_s(line, "board window: UpdateLayeredWindow failed (error %lu), drawn %d x %d %s, window %ld x %ld", GetLastError(), w, h,
					at ? "with a new place" : "in place", now.right - now.left, now.bottom - now.top);
				ProjectLog(line, L"");
			}
		}
		ReleaseDC(nullptr, screen);
	}
	LeaveCriticalSection(&gBoardPaintLock);
}

static void BoardPaint(HWND wnd)
{
	// A layered window drawn by UpdateLayeredWindow keeps its picture:
	// nothing to paint here but to say so.
	PAINTSTRUCT ps;
	BeginPaint(wnd, &ps);
	EndPaint(wnd, &ps);
}

// The board's thread: wheel notches come to it straight from the mouse hook
// (gBoardWheelDelta and gBoardWheelPt, then gBoardAnimEvent), not through
// ZBrush's message queue; it steps the zoom and draws each frame, then waits
// for the screen's next redraw (DwmFlush).
static HANDLE gBoardAnimEvent = nullptr;
static volatile LONG gBoardWheelDelta = 0;
static volatile LONG gBoardWheelPt = 0;  // MAKELONG(x, y), screen

static DWORD WINAPI BoardAnimThread(void*)
{
	using FlushFn = HRESULT(WINAPI*)();
	HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
	FlushFn flush = dwm ? reinterpret_cast<FlushFn>(GetProcAddress(dwm, "DwmFlush")) : nullptr;
	for (;;) {
		WaitForSingleObject(gBoardAnimEvent, INFINITE);
		for (;;) {
			HWND wnd = gBoardWnd;
			const LONG delta = InterlockedExchange(&gBoardWheelDelta, 0);
			if (!wnd || !IsWindowVisible(wnd)) {
				EnterCriticalSection(&gOverlayLock);
				gBoardZoomGoal = 0;
				gBoardZoomTiming.on = false;
				LeaveCriticalSection(&gOverlayLock);
				break;
			}
			if (delta) {
				const LONG packed = gBoardWheelPt;
				const POINT pt = {static_cast<short>(LOWORD(packed)), static_cast<short>(HIWORD(packed))};
				POINT c = pt, o = {0, 0};
				RECT cr;
				ScreenToClient(wnd, &c);
				ClientToScreen(wnd, &o);
				GetClientRect(wnd, &cr);
				if (c.y < cr.bottom - kBoardBar) {
					EnterCriticalSection(&gOverlayLock);
					BoardWheelSmooth(delta, pt, o.x, o.y);
					LeaveCriticalSection(&gOverlayLock);
				}
			}
			EnterCriticalSection(&gOverlayLock);
			const bool zooming = gBoardZoomGoal > 0;
			const bool going = zooming && BoardZoomStep();
			LeaveCriticalSection(&gOverlayLock);
			if (zooming || delta)
				BoardRender(wnd, true);
			if (!going && !gBoardWheelDelta) {
				EnterCriticalSection(&gOverlayLock);
				BoardZoomTiming t = gBoardZoomTiming;
				gBoardZoomTiming.on = false;
				LeaveCriticalSection(&gOverlayLock);
				if (t.on) {
					char line[320];
					sprintf_s(line,
						"board zoom: %d notches; hook to thread %.1f ms, thread to first frame %.1f ms; %d frames over %.0f ms, painting %.1f ms each "
						"on average, longest %.1f ms, longest gap %.1f ms",
						t.notches, t.posted > 0 ? t.got - t.posted : -1.0, t.firstFrame > 0 ? t.firstFrame - t.got : -1.0, t.frames,
						t.lastFrame - t.firstFrame, t.frames ? t.sumPaint / t.frames : 0.0, t.maxPaint, t.maxGap);
					ProjectLog(line, L"");
				}
				break;
			}
			if (!flush || FAILED(flush()))
				Sleep(8);
		}
	}
}

// A wheel notch over the board's window, for the board's thread. Any thread;
// takes no lock.
static void BoardWheelQueue(int delta, POINT pt)
{
	static LONG started = 0;
	if (!InterlockedExchange(&started, 1)) {
		gBoardAnimEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (HANDLE t = CreateThread(nullptr, 0, BoardAnimThread, nullptr, 0, nullptr))
			CloseHandle(t);
	}
	while (!gBoardAnimEvent)
		Sleep(0);
	gBoardWheelPostedUs = static_cast<LONGLONG>(NowMs() * 1000);
	InterlockedExchange(&gBoardWheelPt, MAKELONG(static_cast<short>(pt.x), static_cast<short>(pt.y)));
	InterlockedExchangeAdd(&gBoardWheelDelta, delta);
	SetEvent(gBoardAnimEvent);
}


// The board's own keys with the cursor over its window, where ZBrush does not
// see them (the cursor is not over ZBrush): the key hook takes them and the
// window acts on them (3 F: fit all, 4-7 undo, redo, save, save as; 1
// widescreen and 2 Switch Mode are its own). Jef's hotkeys are taken before
// this, here as everywhere (JefKeyHook).
static const UINT WM_RS_BOARDKEY = WM_APP + 42;
static const UINT WM_RS_BOARDWHEEL = WM_APP + 43;  // wp the wheel's delta, lp the cursor (screen)
static const WPARAM kBoardFinishEdit = 8;

// The wheel with the cursor over the board's window: posted to it (the
// mouse hook's thread, no lock taken). False if the cursor is elsewhere.
static bool BoardWheelPost(int delta)
{
	HWND wnd = gBoardWnd;
	POINT pt;
	if (!delta || !wnd || !IsWindowVisible(wnd) || !ZBrushInFront() || !GetCursorPos(&pt) || WindowFromPoint(pt) != wnd)
		return false;
	BoardWheelQueue(delta, pt);
	return true;
}

static bool BoardKeyHook(DWORD vk, bool down)
{
	HWND wnd = gBoardWnd;
	if (vk == VK_RETURN || vk == VK_ESCAPE) {
		static bool consumed[2] = {};
		bool& held = consumed[vk == VK_ESCAPE];
		if (!down) return std::exchange(held, false);
		if (held) return true;
		if (!BoardOn() || !wnd || !IsWindowVisible(wnd) || !gBoardEdit || !JefHotkeyWindowActive() ||
			((GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_MENU)) & 0x8000) || SafeKeysToText(vk))
			return false;
		held = PostMessageW(wnd, WM_RS_BOARDKEY, kBoardFinishEdit, 0) != 0;
		return held;
	}
	if (!BoardOn() || !wnd || !IsWindowVisible(wnd) || !ZBrushInFront())
		return false;
	POINT cur;
	RECT r;
	if (!GetCursorPos(&cur) || !GetWindowRect(wnd, &r) || !PtInRect(&r, cur))
		return false;
	const int ch = HotkeyChar(vk);
	if (!ch)
		return false;
	const int code = ch | ((GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 256 : 0) | ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 512 : 0) |
		((GetAsyncKeyState(VK_MENU) & 0x8000) ? 1024 : 0);
	// Jef's hotkeys are taken before this (JefKeyHook), over the board too.
	// F, by itself: the view fitted round all the images.
	// Ctrl+Z undo, Ctrl+Shift+Z or Ctrl+Y redo, Ctrl+S save, Ctrl+Shift+S
	// save as: ZBrush's and PureRef's keys.
	const WPARAM which = code == 'f' ? 3 : code == ('z' | 512) ? 4 : code == ('z' | 512 | 256) || code == ('y' | 512) ? 5 : code == ('s' | 512) ? 6
			: code == ('s' | 512 | 256) ? 7 : 0;
	if (!which)
		return false;
	if (down)
		PostMessageW(wnd, WM_RS_BOARDKEY, which, 0);
	return true;  // ZBrush sees neither the press nor the release
}

// The board window's timer for a drag (1 is its placement timer).
static const UINT_PTR kBoardDragTimer = 2;

// Whether the button that started the board's drag is down now (the
// physical buttons: left and right swapped if Windows swaps them).
static bool BoardDragButtonHeld()
{
	const WPARAM b = gBoardButton;
	const int vk = b == WM_MBUTTONDOWN ? VK_MBUTTON : GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
	return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static LRESULT CALLBACK BoardWndProc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_RS_BOARDKEY:
		if (wp == kBoardFinishEdit) {
			EnterCriticalSection(&gOverlayLock);
			if (BoardOn() && gBoardEdit.exchange(false)) {
				if (gBoardDrag) BoardRelease();
				BoardRedraw();
			}
			LeaveCriticalSection(&gOverlayLock);
			KillTimer(wnd, kBoardDragTimer);
			if (GetCapture() == wnd) ReleaseCapture();
			return 0;
		}
		if (wp == 6 || wp == 7) {
			// Save, Save As: their dialogs take no lock.
			if (wp == 6)
				BoardSaveCurrent(gZBrushWnd);
			else
				BoardSaveDialog(gZBrushWnd);
			EnterCriticalSection(&gOverlayLock);
			BoardRedraw();
			LeaveCriticalSection(&gOverlayLock);
			return 0;
		}
		EnterCriticalSection(&gOverlayLock);
		if (wp == 4 || wp == 5) {
			BoardUndo(wp == 5);
		} else if (wp == 1) {
			BoardSetWide(!gBoardWide);
		} else if (wp == 3) {
			RECT cr;
			GetClientRect(wnd, &cr);
			BoardFit(cr.right, cr.bottom - kBoardBar);
		} else {
			// Switch Mode from Board Mode: back to the mode it came from (the
			// window goes with it); Classic if that was PureRef and no view has
			// an image (PureRef Mode is greyed then, build 405).
			LoadViews();
			gMode = gModeBeforeBoard == 1 && AnyViewImage() ? 1 : 0;
			gBoardWide = false;
			SaveDisplay();
			gRedrawPending = true;
			ShowWindow(wnd, SW_HIDE);
			if (gOverlayWnd)
				PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
		}
		LeaveCriticalSection(&gOverlayLock);
		return 0;
	case WM_RS_BOARDASK:
		BoardAsk();
		return 0;
	case WM_RS_BOARDPAINT:
		InterlockedExchange(&gBoardPaintAsked, 0);
		if (IsWindowVisible(wnd))
			BoardRender(wnd, false);
		return 0;
	case WM_RS_BOARDWHEEL:
	case WM_MOUSEWHEEL: {
		// From the hook, or (if it got here anyway) Windows: never passed on,
		// as DefWindowProc would to ZBrush, the owner.
		const POINT pt = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
		const int delta = msg == WM_MOUSEWHEEL ? GET_WHEEL_DELTA_WPARAM(wp) : static_cast<int>(wp);
		POINT c = pt, o = {0, 0};
		RECT cr;
		ScreenToClient(wnd, &c);
		ClientToScreen(wnd, &o);
		GetClientRect(wnd, &cr);
		if (c.y < cr.bottom - kBoardBar)
			BoardWheelQueue(delta, pt);
		return 0;
	}
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT:
		BoardPaint(wnd);
		return 0;
	case WM_TIMER: {
		if (wp == kBoardDragTimer) {
			// A drag follows the cursor until its button is really let go,
			// whatever happens to the mouse capture meanwhile (the board
			// shares ZBrush's thread, and ZBrush taking the capture ended a
			// fast middle-button drag mid-way: 2027).
			POINT s;
			const bool held = BoardDragButtonHeld();
			EnterCriticalSection(&gOverlayLock);
			if (gBoardDrag && held && GetCursorPos(&s))
				BoardMove(s);
			else if (gBoardDrag && !held)
				BoardRelease();
			const bool going = gBoardDrag != 0;
			LeaveCriticalSection(&gOverlayLock);
			if (!going) {
				KillTimer(wnd, kBoardDragTimer);
				if (GetCapture() == wnd)
					ReleaseCapture();
			}
			return 0;
		}
		// Follows ZBrush's window and the panel; gone with Board Mode or the
		// overlay (and back minimised next time), and hidden while ZBrush's
		// screensaver shows (its loop dispatches this timer).
		const bool saver = zbn::ScreensaverOn();
		EnterCriticalSection(&gOverlayLock);
		if (gBoardViewDirty && gBoardZoomGoal <= 0 && GetTickCount() - gBoardViewAt > 400) {
			gBoardViewDirty = false;
			SaveBoard(false);
		}
		const bool keep = gMode == 2 && gOverlay.visible;
		if (!keep)
			gBoardWide = false;
		LeaveCriticalSection(&gOverlayLock);
		if (saver) {
			ShowWindow(wnd, SW_HIDE);
			return 0;
		}
		const bool was = IsWindowVisible(wnd) != 0;
		if (keep)
			BoardPlace(wnd);
		else
			ShowWindow(wnd, SW_HIDE);
		if (was != (IsWindowVisible(wnd) != 0)) {
			// The panel draws the images while the window is not up.
			EnterCriticalSection(&gOverlayLock);
			gRedrawPending = true;
			LeaveCriticalSection(&gOverlayLock);
			if (gOverlayWnd)
				PostMessageW(gOverlayWnd, WM_RS_REDRAW, 0, 0);
		}
		return 0;
	}
	case WM_RBUTTONDOWN:
		// Any click on the board closes ZBrush's open menus, as a click off
		// them does in ZBrush; the board no longer cuts them out.
		if (SafeClosePopups())
			BoardPlace(wnd);
		return 0;
	case WM_LBUTTONDOWN:
	case WM_MBUTTONDOWN: {
		if (SafeClosePopups())
			BoardPlace(wnd);
		const POINT pt = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
		RECT r;
		GetClientRect(wnd, &r);
		if (pt.y >= r.bottom - kBoardBar) {
			const RECT add = BoardButton(kBoardBtnAdd, r.right, r.bottom), edit = BoardButton(kBoardBtnEdit, r.right, r.bottom);
			const RECT save = BoardButton(kBoardBtnSave, r.right, r.bottom), load = BoardButton(kBoardBtnLoad, r.right, r.bottom);
			const RECT saveAs = BoardButton(kBoardBtnSaveAs, r.right, r.bottom);
			const RECT wideBtn = BoardButton(kBoardBtnWide, r.right, r.bottom);
			const RECT newBtn = BoardButton(kBoardBtnNew, r.right, r.bottom), clear = BoardButton(kBoardBtnClear, r.right, r.bottom);
			if (msg == WM_LBUTTONDOWN && PtInRect(&newBtn, pt)) {
				BoardNewDialog(gZBrushWnd);
			} else if (msg == WM_LBUTTONDOWN && PtInRect(&clear, pt)) {
				BoardClearDialog(gZBrushWnd);
			} else if (msg == WM_LBUTTONDOWN && PtInRect(&wideBtn, pt)) {
				EnterCriticalSection(&gOverlayLock);
				BoardSetWide(!gBoardWide);
				LeaveCriticalSection(&gOverlayLock);
			} else if (msg == WM_LBUTTONDOWN && PtInRect(&save, pt)) {
				EnterCriticalSection(&gOverlayLock);
				const bool can = BoardBar().canSave;
				LeaveCriticalSection(&gOverlayLock);
				if (can)
					BoardSaveCurrent(gZBrushWnd);
			} else if (msg == WM_LBUTTONDOWN && (PtInRect(&saveAs, pt) || PtInRect(&load, pt))) {
				BoardFileDialog(gZBrushWnd, PtInRect(&saveAs, pt) != 0);
				EnterCriticalSection(&gOverlayLock);
				BoardRedraw();
				LeaveCriticalSection(&gOverlayLock);
			} else if (msg == WM_LBUTTONDOWN && PtInRect(&add, pt)) {
				BoardAddDialog(gZBrushWnd, r.right, r.bottom - kBoardBar);
			} else if (msg == WM_LBUTTONDOWN && PtInRect(&edit, pt)) {
				EnterCriticalSection(&gOverlayLock);
				gBoardEdit = !gBoardEdit;
				BoardRedraw();
				LeaveCriticalSection(&gOverlayLock);
			}
			return 0;
		}
		POINT s = pt, o = {0, 0};
		ClientToScreen(wnd, &s);
		ClientToScreen(wnd, &o);
		SetCapture(wnd);
		EnterCriticalSection(&gOverlayLock);
		if (!gBoardDrag)
			BoardPress(msg, s, o.x, o.y);
		const bool dragging = gBoardDrag != 0;
		LeaveCriticalSection(&gOverlayLock);
		if (dragging)
			SetTimer(wnd, kBoardDragTimer, 15, nullptr);
		return 0;
	}
	case WM_MOUSEMOVE: {
		POINT s = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
		ClientToScreen(wnd, &s);
		EnterCriticalSection(&gOverlayLock);
		if (gBoardDrag)
			BoardMove(s);
		LeaveCriticalSection(&gOverlayLock);
		return 0;
	}
	case WM_LBUTTONUP:
	case WM_MBUTTONUP: {
		// Only the button that started the drag ends it.
		EnterCriticalSection(&gOverlayLock);
		const WPARAM down = msg == WM_LBUTTONUP ? WM_LBUTTONDOWN : WM_MBUTTONDOWN;
		if (gBoardDrag && down == gBoardButton)
			BoardRelease();
		const bool going = gBoardDrag != 0;
		LeaveCriticalSection(&gOverlayLock);
		if (!going) {
			KillTimer(wnd, kBoardDragTimer);
			if (GetCapture() == wnd)
				ReleaseCapture();
		}
		return 0;
	}
	case WM_CAPTURECHANGED:
		// Taken by someone else (ZBrush, on the same thread): a drag whose
		// button is still down goes on (the drag timer follows the cursor);
		// one whose button is up ends.
		if (!BoardDragButtonHeld()) {
			EnterCriticalSection(&gOverlayLock);
			if (gBoardDrag)
				BoardRelease();
			LeaveCriticalSection(&gOverlayLock);
			KillTimer(wnd, kBoardDragTimer);
		}
		return 0;
	}
	return DefWindowProcW(wnd, msg, wp, lp);
}

// The board's window, made the first time and placed. Caller holds
// gOverlayLock, on ZBrush's UI thread.
static bool BoardEnsureWindow()
{
	if (!gBoardWnd) {
		HINSTANCE inst = reinterpret_cast<HINSTANCE>(&__ImageBase);
		WNDCLASSEXW wc = {sizeof wc};
		wc.lpfnWndProc = BoardWndProc;
		wc.style = CS_HREDRAW | CS_VREDRAW;  // all of it drawn again when its size changes
		wc.hInstance = inst;
		wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
		wc.lpszClassName = L"JefBoard";
		RegisterClassExW(&wc);
		gBoardWnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, L"JefBoard", L"Jef Board", WS_POPUP, 0, 0, 10, 10, gZBrushWnd,
			nullptr, inst, nullptr);
		if (!gBoardWnd)
			return false;
		SetTimer(gBoardWnd, 1, 30, nullptr);  // quick enough for the tooltip's cut-out
		// The question when ZBrush closes with the board not saved.
		if (GetWindowThreadProcessId(gZBrushWnd, nullptr) == GetCurrentThreadId())
			ProjectLog(SetWindowSubclass(gZBrushWnd, BoardZBrushProc, 1, 0) ? "board: will ask when zbrush closes with the board not saved"
																			: "board: could not watch zbrush closing", L"");
		// Moved with ZBrush's window as it moves: called by Windows inside
		// ZBrush's own move of its window (in context: Jef is in ZBrush's
		// process), not queued for later. Queued (out of context, before
		// build 316) it waited while ZBrush dragged its window by its own
		// title bar, and the board stayed put until the drag ended.
		DWORD pid = 0;
		const DWORD tid = GetWindowThreadProcessId(gZBrushWnd, &pid);
		const HWINEVENTHOOK follow = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, reinterpret_cast<HMODULE>(&__ImageBase),
			[](HWINEVENTHOOK, DWORD, HWND hwnd, LONG obj, LONG, DWORD, DWORD) {
				if (hwnd == gZBrushWnd && obj == OBJID_WINDOW && gBoardWnd && IsWindowVisible(gBoardWnd))
					BoardPlace(gBoardWnd, true);
			},
			pid, tid, WINEVENT_INCONTEXT);
		ProjectLog(follow ? "board window: follows zbrush's window as it moves" : "board window: could not follow zbrush's window as it moves", L"");
		int top = -1;
		const bool found = zbn::MenuBarTop(top);
		char line[96];
		sprintf_s(line, "board window: ZBrush's title bar ends at %d (%s)", top, found ? "its menu bar's top" : "menu bar not found: the client's top");
		ProjectLog(line, L"");
	}
	if (gMode == 2 && gOverlay.visible) {
		BoardPlace(gBoardWnd);
		BoardRedraw();
	}
	return true;
}

// The window soon, from where it can't be made now (inside ZBrush's blit):
// a timer on ZBrush's UI thread, run by its message loop.
static void BoardWindowSoon()
{
	static UINT_PTR timer = 0;
	if (timer || gBoardWnd)
		return;
	timer = SetTimer(nullptr, 0, 1, [](HWND, UINT, UINT_PTR id, DWORD) {
		KillTimer(nullptr, id);
		timer = 0;
		EnterCriticalSection(&gOverlayLock);
		BoardEnsureWindow();
		LeaveCriticalSection(&gOverlayLock);
	});
}

// Board Mode. "show": the board's window up now (after Board Mode is
// chosen); "add": asks for images (any number) and puts them on the board,
// returning how many; "clear": takes every image off; "count": how many there
// are; "edit N" and "wide N": Edit (a cross on each image takes it off) and
// widescreen on (1), off (0) or switched (-1), returning which it is now.
ZFUNC RSBoard(char* text, double, char*, int, char*, int, char**)
{
	char cmd[16] = {0};
	int n = -2;
	if (!text || sscanf(text, "%15s %d", cmd, &n) < 1)
		return -1;
	EnsureLock();
	if (!strcmp(cmd, "save") || !strcmp(cmd, "load")) {
		EnterCriticalSection(&gOverlayLock);
		HWND owner = gZBrushWnd;
		LeaveCriticalSection(&gOverlayLock);
		return static_cast<float>(BoardFileDialog(owner, cmd[0] == 's'));
	}
	if (!strcmp(cmd, "add")) {
		HWND owner = gZBrushWnd;
		int aw = 600, ah = 600;
		EnterCriticalSection(&gOverlayLock);
		if (BoardWindowUp()) {
			RECT r;
			GetClientRect(gBoardWnd, &r);
			aw = r.right;
			ah = r.bottom - kBoardBar;
		} else if (gOverlay.pixelsPerDoc > 0) {
			int px, py;
			PanelRect(static_cast<int>(gOverlay.docW * gOverlay.pixelsPerDoc + 0.5), static_cast<int>(gOverlay.docH * gOverlay.pixelsPerDoc + 0.5), px, py, aw, ah);
		}
		LeaveCriticalSection(&gOverlayLock);
		return static_cast<float>(BoardAddDialog(owner, aw, ah));
	}
	EnterCriticalSection(&gOverlayLock);
	LoadBoard();
	float result = -1;
	if (!strcmp(cmd, "show")) {
		// Board Mode always opens minimised.
		gBoardWide = false;
		result = BoardEnsureWindow() ? 1.0f : 0.0f;
	} else if (!strcmp(cmd, "count") || !strcmp(cmd, "clear")) {
		// JEF > Clear Board, which asks first itself: the same as the bar's
		// Clear (until build 406 this started a new board, now the bar's New).
		if (!strcmp(cmd, "clear"))
			BoardClearLocked();
		result = static_cast<float>(gBoard.size());
	} else if (!strcmp(cmd, "edit")) {
		if (n == -1)
			gBoardEdit = !gBoardEdit;
		else if (n >= 0)
			gBoardEdit = n != 0;
		if (n != -2)
			BoardRedraw();
		result = gBoardEdit ? 1.0f : 0.0f;
	} else if (!strcmp(cmd, "wide")) {
		const bool want = n == -1 ? !gBoardWide : n >= 0 ? n != 0 : gBoardWide;
		BoardEnsureWindow();
		if (want != gBoardWide && (!want || (gMode == 2 && gOverlay.visible)))
			BoardSetWide(want);
		result = gBoardWide ? 1.0f : 0.0f;
	}
	LeaveCriticalSection(&gOverlayLock);
	return result;
}
