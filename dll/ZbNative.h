// ZBrush 2023.1.1 internals, read in-process (the plugin DLL runs inside
// ZBrush). Found with IDA in an unpacked dump of the running ZBrush (the
// exe on disk is packed; the code exists only at runtime). Everything is
// located by byte signature in ZBrush's code at start and checked; nothing
// of ZBrush's code is ever written. The only write is one import slot
// (SetDIBitsToDevice), which the loader fills at runtime.
//
// Objects (offsets in bytes):
//   document D = *g_ZDocument
//     D+0x858 position x y z (TransformGet's), D+0x870 scale x y z,
//     D+0x8B0 (scale + 0x40) 3x3 rotation matrix times the scale (row-major floats),
//     D+160 the composite image I (pointer), D+792 the view V (pointer),
//     D+1064 depth at and above which a pixel is empty (float)
//   image: +64 width, +68 height (floats), +144 memory handle whose data
//     pointer is at +64, +160 bits per pixel, +164 bytes per row
//     I+272 its depth image (32-bit floats), I+280 its shaded image (the
//     canvas exactly as ZBrush shows it, at zoom 1)
//   view V: +0x40 size, +0x90 inner rect (x0 y0 x1 y1, view pixels),
//     +0x150 document size, +0x160 document origin in the view,
//     +0x168 zoom (window pixels per document pixel), +0x16C/+0x170 the
//     document origin in window-image pixels (floats)
//   window image (*g_WindowImage): the whole interface, 32 bpp top-down;
//     its pixel (x, y) is the client pixel (x, y) of ZBrush's main window
//   projection record: +12 eye distance, +16 flags (bit 0 Persp drawing)
#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace zbn {

struct Img {
	unsigned char* px = nullptr;
	int w = 0, h = 0, stride = 0, bpp = 0;
	uintptr_t obj = 0;
	const float* Row(int y) const { return reinterpret_cast<const float*>(px + static_cast<size_t>(y) * stride); }
	const uint32_t* Row32(int y) const { return reinterpret_cast<const uint32_t*>(px + static_cast<size_t>(y) * stride); }
};

struct ViewMap {
	double ox = 0, oy = 0;   // document (0, 0) in window-image pixels
	double zoom = 1;         // window pixels per document pixel
	double docW = 0, docH = 0;
	int vx0 = 0, vy0 = 0, vx1 = 0, vy1 = 0;  // the canvas (inner view rect), window pixels
};

struct State {
	bool tried = false, ok = false;
	std::string why;
	uintptr_t docGlobal = 0, winGlobal = 0, projGlobal = 0;
	// For the Thumbnail View's rectangle (optional: 0 if not found).
	uintptr_t uiGlobal = 0, thumbOffGlobal = 0, thumbImgGlobal = 0;
	// The menu bar and the routine that lays out a window's items (optional).
	uintptr_t menuBarGlobal = 0, layoutFn = 0;
	// ZBrush's code, from its PE function table (.pdata): patterns are looked
	// for only here, and a function's start is checked against the table.
	uintptr_t codeLo = 0, codeHi = 0;
	const RUNTIME_FUNCTION* fns = nullptr;
	DWORD fnCount = 0;
	std::string version;  // ZBrush.exe's file version, for the log
	std::string notes;    // what was read from ZBrush's code, what was not
	// Field offsets read from ZBrush's own instructions when found (else the
	// values of ZBrush 2023.1.1, where they were found with IDA).
	uint32_t oDocView = 792, oCamPos = 0x858, oCamScale = 0x870;
	// The rotation matrix follows the scale by 0x40 (2023.1.1: 0x870/0x8B0;
	// 2022.0.6: 0x7C8/0x808, the whole camera block 0xA8 lower).
	uint32_t CamRot() const { return oCamScale + 0x40; }
	uintptr_t lo = 0, hi = 0;  // ZBrush.exe's image
};
inline State& S() { static State s; return s; }

inline bool Readable(const void* p, size_t n)
{
	MEMORY_BASIC_INFORMATION m;
	const uintptr_t a = reinterpret_cast<uintptr_t>(p);
	if (!a || VirtualQuery(p, &m, sizeof m) != sizeof m || m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
		return false;
	return a + n <= reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
}

// Every match of an IDA-style pattern ("48 8B ? ?", first byte not a
// wildcard) in ZBrush's code, up to max of them.
inline std::vector<uintptr_t> FindAll(const char* pattern, size_t max = 4096)
{
	unsigned char bytes[64];
	bool any[64];
	int n = 0;
	for (const char* p = pattern; *p && n < 64;) {
		if (*p == ' ') { ++p; continue; }
		if (*p == '?') { any[n] = true; bytes[n++] = 0; ++p; continue; }
		any[n] = false;
		bytes[n++] = static_cast<unsigned char>(strtoul(p, nullptr, 16));
		p += 2;
	}
	std::vector<uintptr_t> out;
	const State& s = S();
	if (!n || any[0])
		return out;
	for (uintptr_t a = s.codeLo; a < s.codeHi && out.size() < max;) {
		MEMORY_BASIC_INFORMATION m;
		if (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof m) != sizeof m)
			break;
		const uintptr_t end = std::min<uintptr_t>(s.codeHi, reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize);
		const bool exec = m.State == MEM_COMMIT && (m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
			!(m.Protect & PAGE_GUARD);
		if (exec && end - a >= static_cast<uintptr_t>(n)) {
			const unsigned char* b = reinterpret_cast<const unsigned char*>(a);
			const unsigned char* last = b + (end - a - n);
			for (const unsigned char* q = b; q <= last && out.size() < max;) {
				q = static_cast<const unsigned char*>(memchr(q, bytes[0], static_cast<size_t>(last - q) + 1));
				if (!q)
					break;
				int k = 1;
				while (k < n && (any[k] || q[k] == bytes[k]))
					++k;
				if (k == n)
					out.push_back(reinterpret_cast<uintptr_t>(q));
				++q;
			}
		}
		a = end;
	}
	return out;
}

// What a pattern resolves to: get(match) for each match (0 where what the
// match means does not check out), when every match that checks out gives
// the same answer (several places in ZBrush may load the same global). 0
// when none checks out or they disagree (never a guess: on another ZBrush
// the pattern may have come to match other code). Notes which.
template <typename Get>
inline uintptr_t FindOne(const char* what, const char* pattern, Get get)
{
	State& s = S();
	uintptr_t value = 0;
	bool clash = false;
	const std::vector<uintptr_t> all = FindAll(pattern);
	for (uintptr_t a : all) {
		const uintptr_t v = get(a);
		if (!v)
			continue;
		clash = clash || (value && v != value);
		value = value ? value : v;
	}
	if (!value || clash) {
		s.notes += std::string(" ") + what + (clash ? ": matches disagree" : all.empty() ? ": not found" : ": no match checks out") + ";";
		return 0;
	}
	return value;
}

inline uintptr_t RipTarget(uintptr_t insn, int dispAt, int insnLen)
{
	int32_t d;
	memcpy(&d, reinterpret_cast<const void*>(insn + dispAt), 4);
	return insn + insnLen + d;
}

inline uint32_t Disp32(uintptr_t at)
{
	uint32_t d;
	memcpy(&d, reinterpret_cast<const void*>(at), 4);
	return d;
}

// A global's address: inside ZBrush's image but outside its code, 8-aligned.
inline bool IsData(uintptr_t a)
{
	const State& s = S();
	return a >= s.lo && a < s.hi && (a < s.codeLo || a >= s.codeHi) && !(a & 7);
}

// a is where a function starts, by ZBrush's function table.
inline bool IsFuncStart(uintptr_t a)
{
	const State& s = S();
	if (!s.fns || a < s.lo)
		return false;
	const DWORD rva = static_cast<DWORD>(a - s.lo);
	DWORD lo = 0, hi = s.fnCount;
	while (lo < hi) {
		const DWORD m = (lo + hi) / 2;
		if (rva < s.fns[m].BeginAddress)
			hi = m;
		else if (rva >= s.fns[m].EndAddress)
			lo = m + 1;
		else
			return rva == s.fns[m].BeginAddress;
	}
	return false;
}

// ZBrush's code range and function table from its PE headers, and its file
// version from its version resource.
inline void ReadImage(HMODULE exe)
{
	State& s = S();
	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe);
	const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const unsigned char*>(exe) + dos->e_lfanew);
	s.lo = reinterpret_cast<uintptr_t>(exe);
	s.hi = s.lo + nt->OptionalHeader.SizeOfImage;
	s.codeLo = s.lo;
	s.codeHi = s.hi;
	const IMAGE_DATA_DIRECTORY& ex = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
	const DWORD count = ex.Size / sizeof(RUNTIME_FUNCTION);
	if (ex.VirtualAddress && count && ex.VirtualAddress + ex.Size <= nt->OptionalHeader.SizeOfImage &&
		Readable(reinterpret_cast<const void*>(s.lo + ex.VirtualAddress), ex.Size)) {
		const auto* f = reinterpret_cast<const RUNTIME_FUNCTION*>(s.lo + ex.VirtualAddress);
		if (f[0].BeginAddress < f[count - 1].EndAddress && f[count - 1].EndAddress <= nt->OptionalHeader.SizeOfImage) {
			s.fns = f;
			s.fnCount = count;
			s.codeLo = s.lo + f[0].BeginAddress;
			s.codeHi = s.lo + f[count - 1].EndAddress;
		}
	}
	s.version = "unknown";
	if (HRSRC r = FindResourceW(exe, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16))) {  // RT_VERSION
		const DWORD size = SizeofResource(exe, r);
		const unsigned char* p = static_cast<const unsigned char*>(LockResource(LoadResource(exe, r)));
		for (DWORD i = 0; p && i + 52 <= size; i += 4) {
			DWORD sig, ms, ls;
			memcpy(&sig, p + i, 4);
			if (sig != 0xFEEF04BD)
				continue;
			memcpy(&ms, p + i + 8, 4);
			memcpy(&ls, p + i + 12, 4);
			s.version = std::to_string(ms >> 16) + "." + std::to_string(ms & 0xFFFF) + "." + std::to_string(ls >> 16) + "." + std::to_string(ls & 0xFFFF);
			break;
		}
	}
}

template <typename T>
inline bool Get(uintptr_t at, T& out)
{
	// Through ReadProcessMemory, which fails instead of faulting: the worker
	// thread reads too, and ZBrush may free what it points to in between.
	SIZE_T got = 0;
	return at && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(at), &out, sizeof(T), &got) && got == sizeof(T);
}

inline uintptr_t Doc()
{
	uintptr_t d = 0;
	return S().ok && Get(S().docGlobal, d) ? d : 0;
}

inline bool ImageOf(uintptr_t obj, Img& out)
{
	out = Img();
	float w = 0, h = 0;
	uintptr_t handle = 0, px = 0;
	int bpp = 0, stride = 0;
	if (!obj || !Get(obj + 64, w) || !Get(obj + 68, h) || !Get(obj + 144, handle) || !Get(obj + 160, bpp) || !Get(obj + 164, stride))
		return false;
	if (!(w >= 1 && w < 65536 && h >= 1 && h < 65536) || (bpp != 32) || stride < static_cast<int>(w) * 4 || !handle || !Get(handle + 64, px) || !px)
		return false;
	out.px = reinterpret_cast<unsigned char*>(px);
	out.w = static_cast<int>(w);
	out.h = static_cast<int>(h);
	out.stride = stride;
	out.bpp = bpp;
	out.obj = obj;
	return Readable(out.px, static_cast<size_t>(out.stride) * out.h);
}

inline bool Window(Img& out)
{
	uintptr_t o = 0;
	return S().ok && Get(S().winGlobal, o) && ImageOf(o, out);
}

inline bool Composite(Img& out)
{
	uintptr_t d = Doc(), i = 0;
	return d && Get(d + 160, i) && ImageOf(i, out);
}

// The composite's planes: 272 depth, 280 shaded colour.
inline bool Plane(int off, Img& out)
{
	uintptr_t d = Doc(), i = 0, p = 0;
	return d && Get(d + 160, i) && i && Get(i + off, p) && ImageOf(p, out);
}
inline bool Depth(Img& out) { return Plane(272, out); }
inline bool Shaded(Img& out) { return Plane(280, out); }

// The current layer's depth plane: ZBrush draws a frame into the composite's
// part by part and copies a finished one into this (D+232 + 16 x current
// layer, current at D+496, count at D+492). The two alike is a finished frame.
inline bool LayerDepth(Img& out)
{
	uintptr_t d = Doc(), layer = 0, p = 0;
	int count = 0, cur = 0;
	if (!d || !Get(d + 492, count) || !Get(d + 496, cur) || count < 1 || count > 256 || cur < 0 || cur >= count)
		return false;
	return Get(d + 232 + 16 * static_cast<uintptr_t>(cur), layer) && layer && Get(layer + 272, p) && ImageOf(p, out);
}

// The current layer's plane at off (272 depth, 280 shaded colour, laid out as
// the composite's): the last finished frame, while the composite holds the
// one being drawn.
inline bool LayerPlane(int off, Img& out)
{
	uintptr_t d = Doc(), layer = 0, p = 0;
	int count = 0, cur = 0;
	if (!d || !Get(d + 492, count) || !Get(d + 496, cur) || count < 1 || count > 256 || cur < 0 || cur >= count)
		return false;
	return Get(d + 232 + 16 * static_cast<uintptr_t>(cur), layer) && layer && Get(layer + off, p) && ImageOf(p, out);
}

inline float EmptyDepth()
{
	float e = 0;
	const uintptr_t d = Doc();
	return d && Get(d + 1064, e) && e > 100 && e < 1e7 ? e : 35839.0f;
}

// The value a depth plane holds where it is empty, as a threshold (empty when
// the value is at least this): the largest value on the plane's border, where
// the empty canvas shows (24000 in some projects, 35840 in others: D+1064
// holds about 35839 in both, so it is only the fallback, for a model that
// covers the whole border). Read through Get: the worker calls it too.
inline float EmptyIn(const Img& z)
{
	float most = -1e30f, v;
	auto at = [&](int x, int y) {
		if (Get(reinterpret_cast<uintptr_t>(z.px) + static_cast<size_t>(y) * z.stride + static_cast<size_t>(x) * 4, v) && v > most)
			most = v;
	};
	for (int x = 0; x < z.w; x += 4) {
		at(x, 0);
		at(x, z.h - 1);
	}
	for (int y = 0; y < z.h; y += 4) {
		at(0, y);
		at(z.w - 1, y);
	}
	// Model depths stay within a few thousand of 0 (the pivot's depth plus the
	// zoom times the model's): an empty value is far beyond them.
	return most >= 10000 && most < 1e7 ? most - 1 : EmptyDepth();
}

inline bool View(ViewMap& v)
{
	const uintptr_t d = Doc();
	uintptr_t vw = 0;
	float f[16];
	if (!d || !Get(d + S().oDocView, vw) || !vw)
		return false;
	float rect[4], size[2], zoom, org[2];
	if (!Get(vw + 0x90, rect) || !Get(vw + 0x150, size) || !Get(vw + 0x160, f) || !Get(vw + 0x168, zoom) || !Get(vw + 0x16C, org))
		return false;
	if (!(zoom > 0.01f && zoom < 100) || !(size[0] >= 1 && size[1] >= 1 && size[0] < 65536 && size[1] < 65536))
		return false;
	v.zoom = zoom;
	v.docW = size[0];
	v.docH = size[1];
	v.ox = org[0];
	v.oy = org[1];
	// The view's own origin in the window: the document's, less where the
	// document sits in the view.
	const double viewX = org[0] - f[0], viewY = org[1] - f[1];
	v.vx0 = static_cast<int>(floor(viewX + rect[0] + 0.5));
	v.vy0 = static_cast<int>(floor(viewY + rect[1] + 0.5));
	v.vx1 = static_cast<int>(floor(viewX + rect[2] + 0.5));
	v.vy1 = static_cast<int>(floor(viewY + rect[3] + 0.5));
	return v.vx1 > v.vx0 && v.vy1 > v.vy0;
}

// ZBrush's Thumbnail View, in window-image pixels, as sub_1414A2780 places it
// for drawing (magnified): shown when the Show switch (interface item at
// +0x8400, bit 0 of +28) is on and the mode float at [[thumbOff]+0x38]+0x70
// is 0; Size (+0x8418, value at +32) times Magnify (+0x8420) on the
// document's longer side, the other by its aspect; at the view's inner
// rectangle's top left, 33 in when the switch at +0xB3A8 is on, then 1 across
// and down. False when it is not shown or not found.
inline bool Thumbnail(const ViewMap& v, int& x0, int& y0, int& x1, int& y1)
{
	const State& s = S();
	uintptr_t ui = 0, show = 0, size = 0, inset = 0, t = 0, d = Doc();
	unsigned char bits = 0;
	float sz = 0, off = 1, dw = 0, dh = 0;
	if (!s.uiGlobal || !s.thumbOffGlobal || !d || !Get(s.uiGlobal, ui) || !ui || !Get(ui + 0x8400, show) || !show ||
		!Get(show + 28, bits) || !(bits & 1) || !Get(ui + 0x8418, size) || !size || !Get(size + 32, sz) || sz < 1 ||
		!Get(s.thumbOffGlobal, t) || !t || !Get(t + 0x38, t) || !t || !Get(t + 0x70, off) || off != 0 ||
		!Get(d + 64, dw) || !Get(d + 68, dh) || dw < 1 || dh < 1)
		return false;
	int in = 0;
	if (Get(ui + 0xB3A8, inset) && inset && Get(inset + 28, bits) && (bits & 1))
		in = 33;
	uintptr_t mag = 0;
	float mg = 1;
	if (!Get(ui + 0x8420, mag) || !mag || !Get(mag + 32, mg) || mg < 1 || mg > 100)
		mg = 1;
	const int n = static_cast<int>(sz) * static_cast<int>(mg), iw = static_cast<int>(dw), ih = static_cast<int>(dh);
	const double w = iw < ih ? static_cast<double>(n) / ih * iw : n, h = iw < ih ? n : static_cast<double>(n) / iw * ih;
	x0 = v.vx0 + in + 1;
	y0 = v.vy0 + in + 1;
	x1 = x0 + static_cast<int>(ceil(w));
	y1 = y0 + static_cast<int>(ceil(h));
	return true;
}

// The thumbnail's own image and the part of it ZBrush copies into the
// Thumbnail View's rectangle (its rect at +72: x0, y0, x1, y1).
inline bool ThumbnailImage(Img& img, float src[4])
{
	const State& s = S();
	uintptr_t o = 0;
	return s.thumbImgGlobal && Get(s.thumbImgGlobal, o) && o && ImageOf(o, img) && Get(o + 72, src[0]) && Get(o + 76, src[1]) &&
		Get(o + 80, src[2]) && Get(o + 84, src[3]) && src[2] > src[0] && src[3] > src[1];
}

// ZBrush's camera: TransformGet's position, its scale, and the rotation
// matrix (rows normalised: the stored one carries the scale).
inline bool Camera(double pos[3], double scale[3], double rot[9])
{
	const uintptr_t d = Doc();
	float p[3], s[3], m[9];
	const State& st = S();
	if (!d || !Get(d + st.oCamPos, p) || !Get(d + st.oCamScale, s) || !Get(d + st.CamRot(), m))
		return false;
	// The matrix must be a rotation times the scale: rows of equal length,
	// at right angles. Anything else is not the camera, so give up.
	double len[3];
	for (int r = 0; r < 3; ++r)
		len[r] = sqrt(double(m[r * 3]) * m[r * 3] + double(m[r * 3 + 1]) * m[r * 3 + 1] + double(m[r * 3 + 2]) * m[r * 3 + 2]);
	for (int i = 0; i < 3; ++i)
		for (int j = i + 1; j < 3; ++j) {
			const double dot = double(m[i * 3]) * m[j * 3] + double(m[i * 3 + 1]) * m[j * 3 + 1] + double(m[i * 3 + 2]) * m[j * 3 + 2];
			if (!(len[i] > 1e-9 && len[j] > 1e-9) || fabs(dot) > 0.02 * len[i] * len[j] || fabs(len[i] - len[j]) > 0.02 * (len[i] + len[j]))
				return false;
		}
	for (int k = 0; k < 3; ++k) {
		pos[k] = p[k];
		scale[k] = s[k];
		if (!(p[k] == p[k]) || !(s[k] > 0))
			return false;
	}
	for (int r = 0; r < 3; ++r) {
		const double len = sqrt(double(m[r * 3]) * m[r * 3] + double(m[r * 3 + 1]) * m[r * 3 + 1] + double(m[r * 3 + 2]) * m[r * 3 + 2]);
		if (!(len > 1e-9 && len < 1e9))
			return false;
		for (int c = 0; c < 3; ++c)
			rot[r * 3 + c] = m[r * 3 + c] / len;
	}
	return true;
}

// The projection record: Persp drawing, and the eye distance.
inline bool Projection(bool& persp, double& eye)
{
	persp = false;
	eye = 0;
	float e = 0;
	uint32_t flags = 0;
	if (!S().ok || !Get(S().projGlobal + 12, e) || !Get(S().projGlobal + 16, flags))
		return false;
	persp = (flags & 1) && e > 0;
	eye = persp ? e : 0;
	return true;
}

// Locates everything; true when all of it was found and reads sanely.
inline bool Resolve()
{
	State& s = S();
	if (s.tried) {
		// Found, but not yet readable (the menu bar's call comes as ZBrush
		// starts, maybe before its document is set up): checked again.
		if (!s.ok && s.docGlobal && s.winGlobal && s.projGlobal) {
			s.ok = true;
			Img w;
			ViewMap v;
			s.ok = Doc() && Window(w) && View(v);
		}
		return s.ok;
	}
	s.tried = true;
	ReadImage(GetModuleHandleW(nullptr));
	// Each pattern counts only where what it means checks out: a global it
	// loads lies in ZBrush's data, a function starts where ZBrush's function
	// table says one does. A pattern whose matches disagree, or with none
	// that checks out, is not used (see FindOne).
	auto data = [](uintptr_t g) { return IsData(g) ? g : 0; };
	// TransformGet's handler: lea r14,[..]; mov rax,[g_ZDocument]; xorps xmm0,xmm0
	const uintptr_t a = FindOne("document", "4C 8D 35 ? ? ? ? 48 8B 05 ? ? ? ? 0F 57 C0", [&](uintptr_t t) { return data(RipTarget(t + 7, 3, 7)); });
	// mov rcx,[g_WindowImage]; mov rdx,rdi; call ..; add rdi,10h
	const uintptr_t b = FindOne("window image", "48 8B 0D ? ? ? ? 48 8B D7 E8 ? ? ? ? 48 83 C7 10", [&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	// lea rdx,[g_ProjRecord]; mov r8d,168h; (copied out in three places)
	const uintptr_t c = FindOne("projection", "48 8D 15 ? ? ? ? 41 B8 68 01 00 00 89 05 ? ? ? ? 48 8D 0D ? ? ? ? E8",
		[&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	// The menu bar (IPalette's handler, sub_1403D0D70: mov rdx,[menu bar];
	// lea r9,[r14+1Ch]; mov byte [rsp+28h],1) and the routine IHide calls to
	// lay a window's items out again (sub_141452C20: calls the window's
	// virtual 2A0h first). Optional, and wanted even where the overlay can't
	// run. The routine is called, not just read: it must start a function by
	// ZBrush's function table.
	s.menuBarGlobal = FindOne("menu bar", "48 8B 15 ? ? ? ? 4D 8D 4E 1C C6 44 24 28 01", [&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	s.layoutFn = FindOne("menu bar layout", "48 89 5C 24 ? 57 48 83 EC 20 48 8B 01 48 8B F9 FF 90 A0 02 00 00 41 B0 01",
		[](uintptr_t t) { return IsFuncStart(t) ? t : 0; });
	if (!a || !b || !c) {
		s.why = "ZBrush " + s.version + " is not one Jef can read:" + s.notes;
		return false;
	}
	s.docGlobal = a;
	s.winGlobal = b;
	s.projGlobal = c;
	// Field offsets, read from ZBrush's instructions that use them, each
	// checked by what else those instructions do.
	// The view: mov rdx,[g_ZDocument]; mov rcx,[rdx+view]; mov eax,[rcx+..].
	const uintptr_t doc = s.docGlobal;
	if (const uintptr_t o = FindOne("view offset", "48 8B 15 ? ? ? ? 48 8B 8A ? ? ? ? 8B 81", [doc](uintptr_t t) -> uintptr_t {
			const uint32_t o = Disp32(t + 10);
			return RipTarget(t, 3, 7) == doc && o >= 0x100 && o < 0x10000 && !(o & 7) ? o : 0;
		}))
		s.oDocView = static_cast<uint32_t>(o);
	// The camera's position and scale, each read as x, y, z: mov rax,
	// [g_ZDocument]; movss xmm0,[rax+o]; movss [rsp+..],xmm0; movss xmm1,
	// [rax+o+4]; movss [rsp+..],xmm1; (xorps xmm1,xmm1 before the scale's z)
	// movss xmm0,[rax+o+8].
	auto xyz = [doc](uintptr_t t, int zAt) -> uintptr_t {
		const uint32_t o = Disp32(t + 11);
		return RipTarget(t, 3, 7) == doc && o >= 0x100 && o < 0x10000 && Disp32(t + 25) == o + 4 && Disp32(t + zAt) == o + 8 ? o : 0;
	};
	if (const uintptr_t o = FindOne("camera position offset",
			"48 8B 05 ? ? ? ? F3 0F 10 80 ? ? ? ? F3 0F 11 44 24 ? F3 0F 10 88 ? ? ? ? F3 0F 11 4C 24 ? F3 0F 10 80 ? ? ? ? EB",
			[&](uintptr_t t) { return xyz(t, 39); }))
		s.oCamPos = static_cast<uint32_t>(o);
	if (const uintptr_t o = FindOne("camera scale offset",
			"48 8B 05 ? ? ? ? F3 0F 10 80 ? ? ? ? F3 0F 11 44 24 ? F3 0F 10 88 ? ? ? ? F3 0F 11 4C 24 ? 0F 57 C9 F3 0F 10 80",
			[&](uintptr_t t) { return xyz(t, 42); }))
		s.oCamScale = static_cast<uint32_t>(o);
	// The Thumbnail View's rectangle (sub_1414A2780): mov rcx,[interface
	// items]; mov rax,[rcx+8400h]; test rax,rax, and mov rax,[..]; xorps
	// xmm1,xmm1; mov rcx,[rax+38h]; mov eax,[rcx+70h]. Optional.
	s.uiGlobal = FindOne("interface items", "48 8B 0D ? ? ? ? 48 8B 81 00 84 00 00 48 85 C0", [&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	s.thumbOffGlobal = FindOne("thumbnail mode", "48 8B 05 ? ? ? ? 0F 57 C9 48 8B 48 38 8B 41 70", [&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	// The thumbnail's image, which ZBrush copies into its rectangle
	// (sub_1414A25C0: mov qword [image],0; mov r9b,1). Optional.
	s.thumbImgGlobal = FindOne("thumbnail image", "48 C7 05 ? ? ? ? 00 00 00 00 41 B1 01", [&](uintptr_t t) { return data(RipTarget(t, 3, 11)); });
	s.ok = true;
	Img w;
	ViewMap v;
	if (!Doc() || !Window(w) || !View(v)) {
		s.ok = false;
		s.why = "ZBrush " + s.version + ": found, but the document, window image or view do not read as expected;" + s.notes;
		return false;
	}
	return true;
}

// Lays ZBrush's menu bar out again, as IHide does for a window it hides
// from. IPalette inserts a new menu in the bar's alphabetical order but
// leaves the bar's layout as it was, so the menu shows at the end until
// something lays the bar out. ZBrush's UI thread only (a ZScript call).
inline bool LayoutMenuBar()
{
	const State& s = S();
	uintptr_t bar = 0;
	if (!s.menuBarGlobal || !s.layoutFn || !Get(s.menuBarGlobal, bar) || !bar)
		return false;
	reinterpret_cast<void(__fastcall*)(uintptr_t)>(s.layoutFn)(bar);
	return true;
}

// Replaces every import slot of ZBrush.exe holding fn with hook (the slot is
// data the unpacker filled at runtime). ZBrush's unpacked image is one
// execute-read-write section, so every readable page is looked at. Returns
// how many were replaced.
inline int HookImport(void* fn, void* hook)
{
	const State& s = S();
	int n = 0;
	for (uintptr_t a = s.lo; a < s.hi;) {
		MEMORY_BASIC_INFORMATION m;
		if (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof m) != sizeof m)
			break;
		const uintptr_t end = std::min<uintptr_t>(s.hi, reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize);
		const bool readable = m.State == MEM_COMMIT && m.Protect && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD));
		if (readable)
			for (uintptr_t p = (a + 7) & ~uintptr_t(7); p + 8 <= end; p += 8)
				if (*reinterpret_cast<void**>(p) == fn) {
					DWORD old;
					if (VirtualProtect(reinterpret_cast<void*>(p), 8, PAGE_READWRITE, &old)) {
						InterlockedExchangePointer(reinterpret_cast<void**>(p), hook);
						VirtualProtect(reinterpret_cast<void*>(p), 8, old, &old);
						++n;
					}
				}
		a = end;
	}
	return n;
}

}  // namespace zbn
