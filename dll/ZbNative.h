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
//     D+1064 depth at and above which a pixel is empty (float, not read:
//     EmptyDepth)
//   (2023.1.1's offsets. Every document offset Jef uses, and the Thumbnail
//   items, are read from ZBrush's own code at start: see Resolve. Checked
//   against 2023.1.1 and 2027.1.0.1 by test\NativeScan.)
//   image: +64 width, +68 height (floats), +144 memory handle whose data
//     pointer is at +64, +160 bits per pixel, +164 bytes per row
//     I+272 its depth image (32-bit floats), I+280 its shaded image (the
//     canvas exactly as ZBrush shows it, at zoom 1); the shaded pixel's top byte
//     is 1 on the model, 0 on the empty canvas, and ZBrush copies it into
//     the window image with the colour (what it draws over the canvas is 0)
//   layer (D+232 + 16 x current, current at D+496: LayersByUse): +272
//     depth only, +280 null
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
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "ZbDecode.h"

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
	uint32_t perspectiveItemAt = 0;  // slot in the native interface table supplying projection bit 0
	// For the Thumbnail View's rectangle (optional: 0 if not found).
	uintptr_t uiGlobal = 0, thumbOffGlobal = 0, thumbImgGlobal = 0;
	// Read from its routine (ThumbnailByShape): the Show, Size, Magnify and
	// inset items' places among the interface items (2023: 8400h, 8418h,
	// 8420h, B3A8h; 2027: 9080h, 9098h, 90A0h, C028h), and in 2027, with no
	// image global, where the view holds the image (+248h).
	uint32_t thumbShowAt = 0, thumbSizeAt = 0, thumbMagAt = 0, thumbInsetAt = 0, thumbImgInView = 0;
	// The menu bar and the routine that lays out a window's items (optional).
	uintptr_t menuBarGlobal = 0, layoutFn = 0;
	uint32_t oFirstChild = 0, oNextSibling = 0, oPaletteCount = 0, oPaletteList = 0;
	// ZBrush's idle check holds this byte at 1 while it runs, and it runs
	// the screensaver (which pumps messages) inside it (optional).
	uintptr_t idleBusyGlobal = 0;
	// ZScript's IPress (sub_1403D84E0) and the item lookup it calls
	// (ZItem_FindOrPress), to press one of ZBrush's buttons as a script does.
	uintptr_t ipressFn = 0, findItemFn = 0;
	// ZBrush's tooltip window ("AWinToolTip"). Optional.
	uintptr_t tooltipGlobal = 0;
	// The UI pointer used for native hit testing and the mouse dispatcher.
	uintptr_t pointerGlobal = 0, pointerEventFn = 0;
	int pointerMoveEvent = 0;
	uintptr_t scriptPointerFn = 0;
	uint32_t oPointerPosition = 0, oPointerCapture = 0;
	// ZBrush's menu manager, and its routines that say whether a popup (a
	// menu dropped down) is open (sub_1414D3340) and close it
	// (sub_1414D3370). Optional.
	uintptr_t popupMgrGlobal = 0, popupOpenFn = 0, popupCloseFn = 0;
	// ZBrush's hotkey tables, the ones you set (qword_14E529310) and its
	// standard ones (qword_14E529308), and its routine that gives the path of
	// the item a key belongs to in one (sub_1405421E0). Optional.
	uintptr_t hotkeyUserGlobal = 0, hotkeyStdGlobal = 0, hotkeyOwnerFn = 0;
	// The routine that writes an item's path ("Tool:SubTool:...") into a
	// buffer (sub_1403FB8C0: record, window, buffer, 1, 0), as ZBrush does
	// when you assign a hotkey. Optional.
	uintptr_t itemPathFn = 0;
	// ZScript's IUnPress (sub_1403D9150), which lets a switch go off as IPress
	// turns one on. Optional.
	uintptr_t iunpressFn = 0;
	// ZScript's IEnable and IDisable (by their ZScript names), which grey an
	// item and give it back, as [IDisable, path] in a script does. Optional.
	uintptr_t ienableFn = 0, idisableFn = 0;
	// Where IPress (and IUnPress) read a command's item path: the text at
	// [command + cmdPtrAt] + cmdTextAt (0xB0, 0x1C in 2023 and 2027), read
	// from the handlers' own instructions (CommandPath).
	uint32_t cmdPtrAt = 0, cmdTextAt = 0;
	// What ZBrush's key handling (sub_1405596C0, a key let go) checks before
	// handing a key to its items: a hotkey being assigned (qword_14E55BD98),
	// a text box with the keys (qword_15CBDD040), and an open popup
	// (qword_15CC8BE18, +70h, +78h) of type 3Ah that wants the key
	// (sub_14055C630). Optional.
	uintptr_t keyAssignGlobal = 0, keyFocusGlobal = 0, keyPopupGlobal = 0, keyPopupWantsFn = 0;
	// ZBrush's code, from its PE function table (.pdata): patterns are looked
	// for only here, and a function's start is checked against the table.
	uintptr_t codeLo = 0, codeHi = 0;
	const RUNTIME_FUNCTION* fns = nullptr;
	DWORD fnCount = 0;
	std::string version;  // ZBrush.exe's file version, for the log
	std::string notes;    // what was read from ZBrush's code, what was not
	// Field offsets read from ZBrush's own instructions; 0 (and the canvas
	// not used) if not found. 2023.1.1, where IDA found them: 792, 0x858, 0x870.
	uint32_t oDocView = 0, oCamPos = 0, oCamScale = 0;
	// The composite image (D+160 in 2023, D+168 in 2027): read from the code
	// that reads its depth plane (DocFieldBySub).
	uint32_t oDocComposite = 0;
	// The document's busy state for the hotkey test (D+1528 in 2023, D+1536
	// in 2027): BusyByUse. 0: Jef runs no hotkey (the key stays ZBrush's).
	uint32_t oDocBusy = 0;
	// The layers (16 bytes each) and the current one's number, the count just
	// before it (2023: 232, 496; 2027: 240, 504): LayersByUse. Optional.
	uint32_t oLayers = 0, oLayerCur = 0;
	// ZBrush's image object (ImageLayoutByBlit: 2023-2027 size 0x40, rect
	// 0x48, pixels' holder 0x90 and pixels at its 0x40, bits 0xA0, row 0xA4).
	// Its windows are images too: their size and rectangle are these. 0: no
	// image reads (nothing Jef draws works).
	uint32_t oImgSize = 0, oImgRect = 0, oImgHolder = 0, oImgPixels = 0, oImgBpp = 0, oImgStride = 0;
	bool imageLayoutFound = false, windowLayoutFound = false, itemLayoutFound = false, popupLayoutFound = false;
	// A window's position and parent, and the view's inner rectangle
	// (ThumbnailByShape: 0x38, 0x68, 0x90).
	uint32_t oWinPos = 0, oWinParent = 0, oViewRect = 0;
	// The view's document size, document origin in the view, zoom and
	// document origin in the window (ViewFieldsByZoomSet: 2025-2027 0x150,
	// 0x160, 0x168, 0x16C). viewLayoutFound false: the historical values.
	uint32_t oViewSize = 0, oViewDocPos = 0, oViewZoom = 0, oViewOrigin = 0;
	bool viewLayoutFound = false;
	// An interface item's record (its window's +R) and flags (ItemFieldsByUse:
	// 0xA8, 0x1C), and its hotkey word (ItemKeyByStore: 2025-2027 0x84).
	uint32_t oItemRecord = 0, oItemFlags = 0, oItemTitle = 0, oItemKey = 0;
	// The open popup's check (PopupKeysByUse: +0x70, +0x78, virtual slot 8,
	// type 0x3A).
	uint32_t popHost = 0, popWindow = 0, popSlot = 0, popType = 0;
	// The rotation matrix follows the scale by 0x40 (2023.1.1: 0x870/0x8B0;
	// 2022.0.6: 0x7C8/0x808, the whole camera block 0xA8 lower).
	uint32_t CamRot() const { return oCamScale + 0x40; }
	uintptr_t lo = 0, hi = 0;  // ZBrush.exe's image
	// While Resolve runs: every reference in ZBrush's code, made in one pass
	// (CodeIndex), each (target RVA << 32 | site RVA), sorted. rip: lea, mov
	// and store with RIP-relative memory, and call [rip]; calls: call rel32.
	// Texts already looked for (FindText). Freed when Resolve is done.
	std::vector<uint64_t> rip, calls;
	std::vector<std::pair<std::string, std::vector<uintptr_t>>> texts;
	// Where texts may be: ZBrush's initialised data, outside its code.
	std::vector<std::pair<uintptr_t, uintptr_t>> dataRanges;
};
inline State& S() { static State s; return s; }

// Nonzero: Get reads directly on this thread (see Get). Set only around
// reads with a fault handler outside them, and cleared by that handler.
inline thread_local int tDirectReads = 0;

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
	// Looked for by its rarest fixed byte (x64 code is full of 48, 8B, 89,
	// 00...: looking for the first byte alone stops millions of times).
	auto common = [](unsigned char c) {
		static const unsigned char kCommon[] = {0x00, 0x48, 0x8B, 0x89, 0x24, 0x4C, 0x0F, 0x44, 0xFF, 0xE8, 0x8D, 0x85, 0x83, 0x01, 0xC0,
			0x45, 0x41, 0x49, 0x4D, 0x08, 0x10, 0x20, 0x28, 0x30, 0x40, 0x50, 0x74, 0x75, 0xC3, 0xCC, 0x33, 0xC7, 0x05, 0x0D, 0x15, 0x1D, 0x35, 0x3D};
		for (unsigned char k : kCommon)
			if (k == c)
				return true;
		return false;
	};
	int key = 0;
	for (int k = 0; k < n; ++k)
		if (!any[k] && !common(bytes[k])) {
			key = k;
			break;
		}
	// The executable stretches of ZBrush's code, then each split among threads
	// (a match may start in one piece and end in the next: each piece looks
	// for starts in its own bytes only, reading past its end as needed).
	std::vector<std::pair<uintptr_t, uintptr_t>> pieces;  // match starts in [first, second]
	const unsigned hw = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
	for (uintptr_t a = s.codeLo; a < s.codeHi;) {
		MEMORY_BASIC_INFORMATION m;
		if (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof m) != sizeof m)
			break;
		const uintptr_t end = std::min<uintptr_t>(s.codeHi, reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize);
		const bool exec = m.State == MEM_COMMIT && (m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
			!(m.Protect & PAGE_GUARD);
		if (exec && end - a >= static_cast<uintptr_t>(n)) {
			const uintptr_t lastStart = end - n, step = (lastStart - a) / hw + 1;
			for (uintptr_t p = a; p <= lastStart; p += step)
				pieces.push_back({p, std::min(lastStart, p + step - 1)});
		}
		a = end;
	}
	std::vector<std::vector<uintptr_t>> found(pieces.size());
	auto scan = [&](size_t i) {
		const unsigned char* q = reinterpret_cast<const unsigned char*>(pieces[i].first) + key;
		const unsigned char* last = reinterpret_cast<const unsigned char*>(pieces[i].second) + key;
		while (q <= last && found[i].size() < max) {
			q = static_cast<const unsigned char*>(memchr(q, bytes[key], static_cast<size_t>(last - q) + 1));
			if (!q)
				break;
			const unsigned char* at = q - key;
			int k = 0;
			while (k < n && (any[k] || at[k] == bytes[k]))
				++k;
			if (k == n)
				found[i].push_back(reinterpret_cast<uintptr_t>(at));
			++q;
		}
	};
	std::vector<std::thread> workers;
	for (size_t i = 1; i < pieces.size(); ++i)
		workers.emplace_back(scan, i);
	if (!pieces.empty())
		scan(0);
	for (std::thread& t : workers)
		t.join();
	for (const auto& f : found)
		for (uintptr_t a : f)
			if (out.size() < max)
				out.push_back(a);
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

// Every reference in ZBrush's code, in one pass (the lookups below ask it
// instead of each going over 250 MB of code): RIP-relative lea, mov load
// and store with REX.W (48/4C 8D, 8B, 89 and ModRM 05/0D/../3D), call
// [rip] (FF 15) and call rel32 (E8), each where its target lies in
// ZBrush's image (calls: in its code). Byte-level, so a few are not
// instructions (bytes inside others): each user decodes what it finds and
// checks it. Made once per Resolve.
inline void CodeIndex()
{
	State& s = S();
	if (!s.rip.empty() || !s.fns)
		return;
	const uint32_t size = static_cast<uint32_t>(s.hi - s.lo);
	const unsigned char* b = reinterpret_cast<const unsigned char*>(s.lo);
	const uint32_t lo = static_cast<uint32_t>(s.codeLo - s.lo) + 1, hi = static_cast<uint32_t>(s.codeHi - s.lo) - 7;
	const uint32_t cLo = static_cast<uint32_t>(s.codeLo - s.lo), cHi = static_cast<uint32_t>(s.codeHi - s.lo);
	static bool interesting[256];
	interesting[0x8B] = interesting[0x8D] = interesting[0x89] = interesting[0xFF] = interesting[0xE8] = true;
	auto scan = [&](uint32_t from, uint32_t to, std::vector<uint64_t>& rip, std::vector<uint64_t>& calls) {
		for (uint32_t k = from; k < to; ++k) {
			const unsigned char c = b[k];
			if (!interesting[c])
				continue;
			if (c == 0x8B || c == 0x8D || c == 0x89) {
				if ((b[k - 1] & 0xFB) != 0x48 || (b[k + 1] & 0xC7) != 0x05)
					continue;
				int32_t d;
				memcpy(&d, b + k + 2, 4);
				const int64_t t = static_cast<int64_t>(k) + 6 + d;
				if (t > 0 && t < size)
					rip.push_back(static_cast<uint64_t>(t) << 32 | (k - 1));
			} else if (c == 0xFF && b[k + 1] == 0x15) {
				int32_t d;
				memcpy(&d, b + k + 2, 4);
				const int64_t t = static_cast<int64_t>(k) + 6 + d;
				if (t > 0 && t < size)
					rip.push_back(static_cast<uint64_t>(t) << 32 | k);
			} else if (c == 0xE8) {
				int32_t d;
				memcpy(&d, b + k + 1, 4);
				const int64_t t = static_cast<int64_t>(k) + 5 + d;
				if (t >= cLo && t < cHi)
					calls.push_back(static_cast<uint64_t>(t) << 32 | k);
			}
		}
	};
	// In parts, on every core (each part's references are its own; the parts
	// together are the whole code, in order).
	const unsigned n = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
	std::vector<std::vector<uint64_t>> rips(n), calls(n);
	std::vector<std::thread> threads;
	const uint32_t step = (hi - lo) / n + 1;
	for (unsigned t = 0; t < n; ++t)
		threads.emplace_back([&, t] { scan(lo + t * step, std::min(hi, lo + (t + 1) * step), rips[t], calls[t]); });
	for (std::thread& t : threads)
		t.join();
	for (unsigned t = 0; t < n; ++t) {
		s.rip.insert(s.rip.end(), rips[t].begin(), rips[t].end());
		s.calls.insert(s.calls.end(), calls[t].begin(), calls[t].end());
	}
	// Not sorted: a Resolve asks a few dozen times, and a pass over these
	// (about 26 MB) costs less than sorting them.
}

// The sites (addresses) the index holds for target, in code order.
inline std::vector<uintptr_t> IndexSites(const std::vector<uint64_t>& idx, uintptr_t target)
{
	const State& s = S();
	std::vector<uintptr_t> out;
	if (target < s.lo || target >= s.hi)
		return out;
	const uint32_t t = static_cast<uint32_t>(target - s.lo);
	for (const uint64_t e : idx)
		if (static_cast<uint32_t>(e >> 32) == t)
			out.push_back(s.lo + static_cast<uint32_t>(e));
	return out;
}

// Frees the index (it holds tens of megabytes) once Resolve is done.
inline void CodeIndexFree()
{
	State& s = S();
	std::vector<uint64_t>().swap(s.rip);
	std::vector<uint64_t>().swap(s.calls);
	s.texts.clear();
}

// Where a function that starts at fn ends, by ZBrush's function table (0 if
// fn does not start one).
inline uintptr_t FuncEnd(uintptr_t fn)
{
	const State& s = S();
	if (!s.fns || fn < s.lo)
		return 0;
	const DWORD rva = static_cast<DWORD>(fn - s.lo);
	DWORD lo = 0, hi = s.fnCount;
	while (lo < hi) {
		const DWORD m = (lo + hi) / 2;
		if (rva < s.fns[m].BeginAddress)
			hi = m;
		else if (rva >= s.fns[m].EndAddress)
			lo = m + 1;
		else
			return rva == s.fns[m].BeginAddress ? s.lo + s.fns[m].EndAddress : 0;
	}
	return 0;
}

// Calls f(insn) for each instruction from at, in order, until f returns
// false, an instruction does not decode, or end (or 4096 instructions).
template <typename F>
inline void Walk(uintptr_t at, uintptr_t end, F f)
{
	// ZBrush's code is all readable (VirtualQuery for each instruction would
	// cost a millisecond each); anything else is checked.
	const State& s = S();
	for (int n = 0; at < end && n < 4096; ++n) {
		if (!(at >= s.codeLo && at + 16 <= s.codeHi) && !Readable(reinterpret_cast<const void*>(at), 16))
			return;
		const Insn i = Decode(at);
		if (!i.len || !f(i))
			return;
		at = i.Next();
	}
}

inline bool RegCopy(const Insn& i, int& to, int& from);
inline uintptr_t FuncOf(uintptr_t a);
inline std::vector<uintptr_t> CallsTo(uintptr_t target, bool through = false);
inline uintptr_t ZScriptHandler(const char* name);
inline std::vector<uintptr_t> TextsInImage(const char* text);
inline std::vector<uintptr_t> LeaRefs(uintptr_t target, unsigned char op = 0x8D);
inline std::vector<Insn> InsnsOf(uintptr_t fn);

// Who has a key, as ZBrush asks when you assign one (2023: sub_1405426E0):
// mov rcx,[your hotkeys]; (one instruction); call owner; test rax,rax; jnz;
// mov rcx,[standard hotkeys]; (one); call owner. Two globals and one routine,
// found by those instructions' meaning (any registers between). Every such
// place must agree.
inline bool HotkeyOwnerByUse(uintptr_t& user, uintptr_t& standard, uintptr_t& owner)
{
	const State& s = S();
	user = standard = owner = 0;
	bool clash = false;
	CodeIndex();
	for (const uint64_t e : s.rip) {
		const unsigned char* q = reinterpret_cast<const unsigned char*>(s.lo + static_cast<uint32_t>(e));
		if (q[0] != 0x48 || q[1] != 0x8B || q[2] != 0x0D)  // mov rcx,[rip+..]
			continue;
		Insn i[10];
		uintptr_t at = reinterpret_cast<uintptr_t>(q);
		int n = 0;
		for (; n < 10; ++n) {
			i[n] = Decode(at);
			if (!i[n].len)
				break;
			at = i[n].Next();
		}
		auto loadRcx = [&](int k) { return k < n && i[k].LoadQ() && i[k].reg == 1 && i[k].base == 16 && IsData(i[k].Rip()); };
		auto callAt = [&](int k) { return k < n && i[k].Call() ? k : (k + 1 < n && i[k + 1].Call() ? k + 1 : -1); };
		if (!loadRcx(0))
			continue;
		const int c1 = callAt(1);
		if (c1 < 0 || c1 + 4 >= n)
			continue;
		const Insn& t = i[c1 + 1];
		const bool test = !t.map && t.op == 0x85 && t.mod == 3 && t.w && t.reg == 0 && t.rm == 0;
		const bool jnz = (!i[c1 + 2].map && i[c1 + 2].op == 0x75) || (i[c1 + 2].map == 1 && i[c1 + 2].op == 0x85);
		if (!test || !jnz || !loadRcx(c1 + 3))
			continue;
		const int c2 = callAt(c1 + 4);
		if (c2 < 0 || i[c2].Target() != i[c1].Target() || !IsFuncStart(i[c1].Target()) || i[0].Rip() == i[c1 + 3].Rip())
			continue;
		clash = clash || (owner && (owner != i[c1].Target() || user != i[0].Rip() || standard != i[c1 + 3].Rip()));
		user = i[0].Rip();
		standard = i[c1 + 3].Rip();
		owner = i[c1].Target();
	}
	if (clash)
		user = standard = owner = 0;
	return owner != 0;
}

// The routine that writes an item's path into a buffer (record, window,
// buffer, 1, 0), as ZBrush's hotkey assigning calls it twice (2023:
// sub_1403FB8C0 from sub_1405426E0; 2027: sub_1408E41D0): in the functions
// that call the hotkey owner routine, the call made with r9b = 1 (mov
// r9b,1 among the four instructions before it). One routine, called at
// least twice, and no other so called.
inline uintptr_t ItemPathByUse(uintptr_t owner)
{
	const State& s = S();
	std::vector<std::pair<uintptr_t, int>> counts;
	std::vector<uintptr_t> done;
	for (uintptr_t site : CallsTo(owner)) {
		const uintptr_t fn = FuncOf(site);
		if (!fn || std::find(done.begin(), done.end(), fn) != done.end())
			continue;
		done.push_back(fn);
		for (DWORD k = 0; k < s.fnCount; ++k) {
			const uintptr_t b = s.lo + s.fns[k].BeginAddress;
			if (b + 0x40000 < fn || b > fn + 0x40000 || FuncOf(b) != fn)
				continue;
			int sinceR9 = 99;
			Walk(b, s.lo + s.fns[k].EndAddress, [&](const Insn& i) {
				++sinceR9;
				// mov r9b,1 (2023-2027), or mov r9d,1 as another compiler
				// may set the same argument.
				if (!i.map && (i.op == 0xB1 || i.op == 0xB9) && i.reg == 9 && i.imm == 1)
					sinceR9 = 0;
				else if (i.Call() && sinceR9 <= 4) {
					auto it = std::find_if(counts.begin(), counts.end(), [&](const auto& c) { return c.first == i.Target(); });
					if (it == counts.end())
						counts.push_back({i.Target(), 1});
					else
						++it->second;
				}
				return true;
			});
		}
	}
	if (counts.size() != 1 || counts[0].second < 2 || !IsFuncStart(counts[0].first))
		return 0;
	return counts[0].first;
}

// Calls f(insn) for every instruction of fn, all its parts (the function
// table splits a function; the parts lie near it).
template <typename F>
inline void WalkAllParts(uintptr_t fn, F f)
{
	const State& s = S();
	for (DWORD k = 0; k < s.fnCount; ++k) {
		const uintptr_t b = s.lo + s.fns[k].BeginAddress;
		if (b + 0x100000 < fn || b > fn + 0x100000 || FuncOf(b) != fn)
			continue;
		Walk(b, s.lo + s.fns[k].EndAddress, f);
	}
}

// ZBrush's screensaver and its idle check. The screensaver is the routine
// that uses its address text (data.pixologic.com/screensaver/...); its one
// caller is the idle check (2023: sub_140A606E0, 2027: sub_141017B60), which
// right after it does call clock; mov [..],eax; mov byte [busy],0: busy is
// the byte that is 1 only while the check runs (and the screensaver with
// it). The check reads its settings (timeout, on/off) from the interface
// items, at +8000h and beyond: the one global it reads that way is the
// interface items (2023: 0x15B5893E0, 2027: 0x15DBD9468).
inline bool ScreensaverByUse(uintptr_t& busy, uintptr_t& ui)
{
	busy = ui = 0;
	const State& s = S();
	uintptr_t idle = 0;
	// Each function using the text (2023 has a second copy, never called
	// this way): the calls to it followed by the busy byte cleared.
	for (uintptr_t text : TextsInImage("https://data.pixologic.com/screensaver/ZBrush/screensaver.txt"))
		for (uintptr_t ref : LeaRefs(text)) {
			const uintptr_t saver = FuncOf(ref);
			for (uintptr_t call : saver ? CallsTo(saver) : std::vector<uintptr_t>()) {
				uintptr_t b = 0;
				bool fromReg = false;
				int n = 0;
				auto byteGlobal = [&](const Insn& i) { return i.base == 16 && i.Rip() >= s.lo && i.Rip() < s.hi && (i.Rip() < s.codeLo || i.Rip() >= s.codeHi); };
				Walk(call, call + 0x40, [&](const Insn& i) {
					// mov byte [rip+g],0 (a byte global: any address in the image),
					// or (2022: sub_140A3C4A0) mov byte [rip+g],dil with edi zeroed
					// earlier; 2022 also has a test/jz/call in between.
					if (!i.map && i.op == 0xC6 && i.imm == 0 && byteGlobal(i))
						b = i.Rip();
					else if (!i.map && i.op == 0x88 && byteGlobal(i))
						b = i.Rip(), fromReg = true;
					return !b && ++n < 8;
				});
				// Stored from a register: the busy byte only if the same check sets
				// it to 1 (mov byte [g],1) before the screensaver.
				if (b && fromReg) {
					bool setsOne = false;
					WalkAllParts(FuncOf(call), [&](const Insn& i) {
						setsOne = setsOne || (!i.map && i.op == 0xC6 && i.imm == 1 && i.base == 16 && i.Rip() == b);
						return !setsOne;
					});
					b = setsOne ? b : 0;
				}
				if (!b)
					continue;
				if ((busy && busy != b) || (idle && idle != FuncOf(call)))
					return false;
				busy = b;
				idle = FuncOf(call);
			}
		}
	if (!busy || !idle)
		return false;
	bool clash = false;
	uintptr_t global[16] = {};
	WalkAllParts(idle, [&](const Insn& i) {
		int to, src;
		if (i.LoadQ() && i.base == 16 && IsData(i.Rip()))
			global[i.reg & 15] = i.Rip();
		else if (i.Mem() && i.base >= 0 && i.base < 16 && global[i.base] && i.disp >= 0x8000) {
			clash = clash || (ui && ui != global[i.base]);
			ui = global[i.base];
		}
		if (RegCopy(i, to, src))
			global[to & 15] = global[src & 15];
		else if (i.Call())
			global[0] = global[1] = global[2] = global[8] = global[9] = global[10] = global[11] = 0;
		else if ((i.LoadQ() || i.Lea()) && i.base != 16 && i.reg < 16)
			global[i.reg] = 0;
		return true;
	});
	if (clash)
		ui = 0;
	return true;
}

// ZBrush's menu bar, from ZScript's IPalette (it adds a palette's menu to
// the bar): the global in rdx at the call that is given the command's item
// path in r9 (2023: mov rdx,[bar]; lea r9,[r14+1Ch]; 2027: mov r9,r14 with
// r14 = [cmd+0B0h]+1Ch; mov rdx,[bar]). Every such call must agree.
inline uintptr_t MenuBarByIPalette()
{
	const State& s = S();
	const uintptr_t fn = ZScriptHandler("IPalette");
	if (!fn || !s.cmdTextAt)
		return 0;
	uintptr_t found = 0;
	bool clash = false;
	int path = 0;  // registers holding the item path
	uintptr_t rdx = 0;
	int sinceRdx = 99;
	WalkAllParts(fn, [&](const Insn& i) {
		int to, src;
		++sinceRdx;
		if (i.Call()) {
			if (rdx && sinceRdx <= 6 && (path >> 9 & 1)) {
				clash = clash || (found && found != rdx);
				found = found ? found : rdx;
			}
			path &= ~(1 << 0 | 1 << 1 | 1 << 2 | 1 << 8 | 1 << 9 | 1 << 10 | 1 << 11);
			rdx = 0;
		} else if (!i.map && i.op == 0x83 && i.mod == 3 && (i.reg & 7) == 0 && i.w && i.imm == static_cast<int64_t>(s.cmdTextAt))
			path |= 1 << (i.rm & 15);  // add r,1Ch
		else if (i.Lea() && i.base >= 0 && i.base < 16 && i.index < 0 && i.disp == static_cast<int32_t>(s.cmdTextAt))
			path |= 1 << (i.reg & 15);  // lea r,[x+1Ch]
		else if (RegCopy(i, to, src))
			path = (path & ~(1 << (to & 15))) | ((path >> (src & 15) & 1) << (to & 15));
		else if (i.LoadQ() && i.reg == 2 && i.base == 16 && IsData(i.Rip())) {
			rdx = i.Rip();
			sinceRdx = 0;
		}
		return true;
	});
	return clash ? 0 : found;
}

// The routine ZBrush calls to lay a window's items out again, as ZScript's
// IHide does after hiding one (2023: sub_141452C20; 2027: sub_141FAE0C0): the
// routine IHide calls that begins by calling a virtual function of its first
// argument (2023: vtable +2A0h; 2027: +298h). One such routine only.
inline uintptr_t LayoutByIHide()
{
	const uintptr_t fn = ZScriptHandler("IHide");
	if (!fn)
		return 0;
	uintptr_t found = 0;
	bool clash = false;
	WalkAllParts(fn, [&](const Insn& c) {
		if (!c.Call() || !IsFuncStart(c.Target()) || c.Target() == found)
			return true;
		bool arg[16] = {}, vt[16] = {}, hit = false;
		arg[1] = true;
		int n = 0;
		Walk(c.Target(), c.Target() + 0x60, [&](const Insn& i) {
			int to, src;
			if (RegCopy(i, to, src)) {
				arg[to & 15] = arg[src & 15];
				vt[to & 15] = vt[src & 15];
			} else if (i.LoadQ() && i.base >= 0 && i.base < 16 && arg[i.base] && i.disp == 0 && i.index < 0)
				vt[i.reg & 15] = true;  // mov r,[arg]: its vtable
			else if (i.CallMem() && i.base >= 0 && i.base < 16 && vt[i.base]) {
				hit = true;
				return false;
			} else if (i.Call())
				return false;
			return ++n < 10;
		});
		if (hit) {
			clash = clash || found;
			found = c.Target();
		}
		return true;
	});
	return clash ? 0 : found;
}

// What ZBrush's key handling (2023: sub_1405596C0, 2027: sub_140A573D0)
// checks before it gives a key to its items: the text box that has the keys
// is the global it compares on the fall-through path after refreshing the
// pointer. A flag store may precede the comparison. The
// hotkey being assigned is the global the same function compares again and
// again (2023 and 2027: 6 times; no other global more than once). False
// unless both are found, each without disagreement.
inline bool KeyHandlerGlobals(uintptr_t& textBox, uintptr_t& assigning, uintptr_t* handlerOut = nullptr)
{
	const State& s = S();
	textBox = assigning = 0;
	if (handlerOut)
		*handlerOut = 0;
	if (!s.pointerEventFn || !s.pointerMoveEvent) return false;
	uintptr_t handler = 0;
	bool clash = false;
	// cmp qword [rip+g],r (2023, 2027) or cmp qword [rip+g],0 (2025).
	auto cmpGlobal = [](const Insn& i) {
		return !i.map && i.w && i.base == 16 && IsData(i.Rip()) &&
			(i.op == 0x39 || i.op == 0x3B || (i.op == 0x83 && (i.reg & 7) == 7 && i.imm == 0));
	};
	for (uintptr_t a = s.codeLo; a + 16 < s.codeHi;) {
		const unsigned char* q = static_cast<const unsigned char*>(memchr(reinterpret_cast<const void*>(a), 0xBA, s.codeHi - 16 - a));
		if (!q)
			break;
		a = reinterpret_cast<uintptr_t>(q) + 1;
		int32_t event;
		memcpy(&event, q + 1, sizeof event);
		if (event != s.pointerMoveEvent) continue;
		bool dispatch = false;
		Walk(a + 4, std::min(s.codeHi, a + 0x28), [&](const Insn& i) {
			if (i.Call()) {
				if (dispatch || i.Target() != s.pointerEventFn) return false;
				dispatch = true;
				return true;
			}
			if (dispatch && cmpGlobal(i)) {
				const uintptr_t owner = FuncOf(i.at);
				if (owner) {
					clash |= textBox && (textBox != i.Rip() || handler != owner);
					textBox = i.Rip();
					handler = owner;
				}
				return false;
			}
			if (dispatch)
				return !i.map && i.Mem() && i.base == 16 && (i.op == 0x88 || i.op == 0xc6);
			return (!i.map && i.modrm && i.mod == 3 && i.w && (i.op == 0x89 || i.op == 0x8b) &&
				(i.op == 0x89 ? i.rm != 2 : i.reg != 2));
		});
	}
	if (clash || !textBox || !handler)
		return false;
	if (handlerOut)
		*handlerOut = handler;
	// Every part of the handler (the function table splits it).
	std::vector<std::pair<uintptr_t, int>> counts;
	for (DWORD k = 0; k < s.fnCount; ++k) {
		const uintptr_t b = s.lo + s.fns[k].BeginAddress;
		if (b + 0x100000 < handler || b > handler + 0x100000 || FuncOf(b) != handler)
			continue;
		Walk(b, s.lo + s.fns[k].EndAddress, [&](const Insn& i) {
			if (cmpGlobal(i)) {
				auto it = std::find_if(counts.begin(), counts.end(), [&](const auto& c) { return c.first == i.Rip(); });
				if (it == counts.end())
					counts.push_back({i.Rip(), 1});
				else
					++it->second;
			}
			return true;
		});
	}
	int most = 0, next = 0;
	for (const auto& c : counts)
		if (c.second > most) {
			next = most;
			most = c.second;
			assigning = c.first;
		} else
			next = std::max(next, c.second);
	if (most < 3 || next > 1 || assigning == textBox) {
		assigning = 0;
		return false;
	}
	return true;
}

// The open popup's check in the same key handler (2023: mov rax,[popup];
// mov rcx,[rax+70h]; mov rcx,[rcx+78h]; mov rax,[rcx]; call [rax+8]; then
// cmp eax,3Ah, and the call that asks the popup whether it wants the key):
// the global, the two fields, the virtual slot, the type and the routine,
// each read from the instructions (tests and jumps between are skipped).
// Every such chain in the handler must agree.
struct PopupKeys {
	uintptr_t global = 0, wantsFn = 0;
	uint32_t host = 0, window = 0, slot = 0, type = 0;
};
inline bool PopupKeysByUse(uintptr_t handler, PopupKeys& out)
{
	out = PopupKeys();
	const State& s = S();
	if (!handler)
		return false;
	const std::vector<Insn> f = InsnsOf(handler);
	bool clash = false;
	auto skip = [](const Insn& i) {  // test r,r and conditional jumps
		return (!i.map && i.op == 0x85 && i.mod == 3) || (!i.map && i.op >= 0x70 && i.op <= 0x7F) || (i.map == 1 && i.op >= 0x80 && i.op <= 0x8F);
	};
	for (size_t k = 0; k < f.size(); ++k) {
		if (!f[k].LoadQ() || f[k].base != 16 || !IsData(f[k].Rip()))
			continue;
		// Each next step: the next instruction that is not a test or a jump.
		size_t m = k;
		auto next = [&]() -> const Insn* {
			for (++m; m < f.size() && m <= k + 16; ++m)
				if (!skip(f[m]))
					return &f[m];
			return nullptr;
		};
		const Insn* a = next();
		if (!a || !a->LoadQ() || a->base != f[k].reg || a->disp <= 0 || a->disp >= 0x400)
			continue;
		const Insn* b = next();
		if (!b || !b->LoadQ() || b->base != a->reg || b->disp <= 0 || b->disp >= 0x400)
			continue;
		const Insn* vt = next();
		if (!vt || !vt->LoadQ() || vt->base != b->reg || vt->disp != 0)
			continue;
		const Insn* call = next();
		if (!call || !call->CallMem() || call->base != vt->reg || call->disp < 0 || call->disp >= 0x400)
			continue;
		// cmp eax,imm within six instructions, then the next direct call.
		uint32_t type = 0;
		uintptr_t wants = 0;
		for (size_t n = m + 1; n < f.size() && n <= m + 30; ++n) {
			const Insn& i = f[n];
			if (!type && n <= m + 6 && !i.map && ((i.op == 0x83 && i.mod == 3 && (i.reg & 7) == 7 && i.rm == 0) || i.op == 0x3D) && i.imm > 0 && i.imm < 0x1000)
				type = static_cast<uint32_t>(i.imm);
			else if (type && i.Call()) {
				wants = i.Target();
				break;
			}
		}
		if (!type || !wants || wants < s.codeLo || wants >= s.codeHi)
			continue;
		const PopupKeys p = {f[k].Rip(), wants, static_cast<uint32_t>(a->disp), static_cast<uint32_t>(b->disp), static_cast<uint32_t>(call->disp), type};
		clash = clash || (out.global && (out.global != p.global || out.wantsFn != p.wantsFn || out.host != p.host || out.window != p.window ||
			out.slot != p.slot || out.type != p.type));
		if (!out.global)
			out = p;
	}
	if (clash)
		out = PopupKeys();
	return out.global != 0;
}

// ZBrush's popup routines, checked by what they do. open? is a leaf routine
// (no stack frame, so no function-table entry): mov rax,[host]; test
// rax,rax; jz (short or near); then the host's shown amount compared as a
// float (ucomiss/vucomiss ..,[rax+X]: 2023-2027 0xE0). close reads the same
// host in its first dozen instructions, as closing it must.
inline bool PopupPairOk(uintptr_t g, uintptr_t open, uintptr_t close)
{
	const State& s = S();
	if (!IsData(g) || open < s.codeLo || open >= s.codeHi || !IsFuncStart(close))
		return false;
	int step = 0;
	uintptr_t host = 0;
	Walk(open, open + 0x30, [&](const Insn& i) {
		if (step == 0) {
			step = i.LoadQ() && i.reg == 0 && i.base == 16 && IsData(i.Rip()) ? 1 : -1;
			host = i.Rip();
		} else if (step == 1)
			step = !i.map && i.op == 0x85 && i.mod == 3 && i.w && i.reg == 0 && i.rm == 0 ? 2 : -1;
		else if (step == 2)
			step = (!i.map && i.op == 0x74) || (i.map == 1 && i.op == 0x84) ? 3 : -1;
		else if (i.map == 1 && (i.op == 0x2E || i.op == 0x2F) && i.Mem() && i.base == 0 && i.disp >= 0x40 && i.disp < 0x400)
			step = 4;
		return step > 0 && step < 4;
	});
	if (step != 4)
		return false;
	bool readsHost = false;
	int n = 0;
	Walk(close, close + 0x60, [&](const Insn& i) {
		readsHost = i.LoadQ() && i.base == 16 && i.Rip() == host;
		return !readsHost && ++n < 12;
	});
	return readsHost;
}

// Closing the popup, as ZBrush does in many places, by the instructions'
// meaning: mov rcx,[g]; call open?; test al,al; jz/jnz (short or near); mov
// rcx,[g]; call close (another instruction may come before each call).
// Every such place must agree (PopupPairOk for each).
inline bool PopupsByUse(uintptr_t& mgr, uintptr_t& open, uintptr_t& close)
{
	mgr = open = close = 0;
	const State& s = S();
	CodeIndex();
	bool clash = false;
	for (const uint64_t e : s.rip) {
		const uintptr_t at = s.lo + static_cast<uint32_t>(e);
		const Insn ld = Decode(at);
		if (!ld.LoadQ() || ld.reg != 1 || ld.base != 16 || !IsData(ld.Rip()))
			continue;
		Insn i[8];
		uintptr_t p = ld.Next();
		int n = 0;
		for (; n < 8; ++n) {
			i[n] = Decode(p);
			if (!i[n].len)
				break;
			p = i[n].Next();
		}
		int k = 0;
		auto callAt = [&](int from) { return from < n && i[from].Call() ? from : (from + 1 < n && i[from + 1].Call() ? from + 1 : -1); };
		const int c1 = callAt(0);
		if (c1 < 0 || c1 + 4 >= n)
			continue;
		k = c1 + 1;
		const bool test = !i[k].map && i[k].op == 0x84 && i[k].mod == 3 && i[k].reg == 0 && i[k].rm == 0;
		const bool jcc = (!i[k + 1].map && (i[k + 1].op == 0x74 || i[k + 1].op == 0x75)) || (i[k + 1].map == 1 && (i[k + 1].op == 0x84 || i[k + 1].op == 0x85));
		if (!test || !jcc || !i[k + 2].LoadQ() || i[k + 2].reg != 1 || i[k + 2].base != 16 || i[k + 2].Rip() != ld.Rip())
			continue;
		const int c2 = callAt(k + 3);
		if (c2 < 0 || !PopupPairOk(ld.Rip(), i[c1].Target(), i[c2].Target()))
			continue;
		clash = clash || (mgr && (mgr != ld.Rip() || open != i[c1].Target() || close != i[c2].Target()));
		if (!mgr) {
			mgr = ld.Rip();
			open = i[c1].Target();
			close = i[c2].Target();
		}
	}
	if (clash)
		mgr = open = close = 0;
	return close != 0;
}

// mov r64,r64: true with the register written and the one read.
inline bool RegCopy(const Insn& i, int& to, int& from)
{
	if (i.map || !i.w || !i.modrm || i.mod != 3 || (i.op != 0x8B && i.op != 0x89))
		return false;
	to = i.op == 0x8B ? i.reg : i.rm;
	from = i.op == 0x8B ? i.rm : i.reg;
	return true;
}

inline bool IndirectCall(const Insn& i)
{
	return !i.map && i.op == 0xff && i.modrm && (i.reg & 7) == 2;
}

// Clear the destinations of the ordinary integer instructions used by the
// path and layout walkers. Compare, test, jumps and memory stores preserve
// the registers they read.
inline int IntegerDestination(const Insn& i)
{
	if (i.map == 1 && (i.op == 0xb6 || i.op == 0xb7 || i.op == 0xbe || i.op == 0xbf)) return i.reg;
	if (i.map) return -1;
	if ((i.op >= 0xb0 && i.op <= 0xbf) || (i.op >= 0x58 && i.op <= 0x5f)) return i.reg;
	if (i.op == 0x63 || i.op == 0x8a || i.op == 0x8b || i.op == 0x8d || i.op == 0x69 || i.op == 0x6b)
		return i.reg;
	if ((i.op <= 0x37 && i.modrm) && (i.op & 3) >= 2) return i.reg;
	if (i.modrm && i.mod == 3 && ((i.op <= 0x37 && (i.op & 3) < 2) || i.op == 0x88 || i.op == 0x89 ||
		(i.op >= 0x80 && i.op <= 0x83 && (i.reg & 7) != 7) || i.op == 0xc6 || i.op == 0xc7 ||
		(i.op == 0xff && (i.reg & 7) < 2))) return i.rm;
	return -1;
}

// IHide's layout routine iterates the receiver's children. Follow the
// receiver into its first load, the child into the routine called in the
// loop and the next link into the test that branches back to that loop.
inline void WindowLinksByLayout(State& s)
{
	if (!s.layoutFn) return;
	struct Link { uint32_t first = 0, next = 0; bool receiver = false; };
	Link regs[16] = {}, tested = {};
	regs[1].receiver = true;
	uintptr_t childCall = 0;
	uint32_t first = 0, next = 0;
	bool clash = false;
	Walk(s.layoutFn, FuncEnd(s.layoutFn), [&](const Insn& i) {
		int to, from;
		if (i.Call() || IndirectCall(i)) {
			if (regs[1].first && !regs[1].next) childCall = i.at;
			for (int reg : {0, 1, 2, 8, 9, 10, 11}) regs[reg] = {};
			tested = {};
		} else if (RegCopy(i, to, from)) {
			regs[to] = regs[from];
		} else if (i.LoadQ() && i.base >= 0 && i.base < 16 && i.index < 0 && i.disp > 0) {
			const Link source = regs[i.base];
			const auto offset = static_cast<uint32_t>(i.disp);
			regs[i.reg] = source.receiver ? Link{offset, 0} :
				source.first && !source.next ? Link{source.first, offset} : Link{};
		} else if (!i.map && i.op == 0x85 && i.w && i.mod == 3 && i.reg == i.rm) {
			tested = regs[i.reg];
		} else if (((!i.map && i.op == 0x75) || (i.map == 1 && i.op == 0x85)) &&
			tested.next && tested.first != tested.next && childCall >= i.Target() && childCall < i.at) {
			clash |= first && (first != tested.first || next != tested.next);
			first = tested.first;
			next = tested.next;
		} else if (const int reg = IntegerDestination(i); reg >= 0) {
			regs[reg] = {};
		}
		return !i.Ret();
	});
	if (!clash) { s.oFirstChild = first; s.oNextSibling = next; }
}

// The menu bar's native tree visitor walks attached children, then each
// detached palette. The latter loop advances a pointer-sized array cursor,
// checks the palette's parent and compares its index with the bar's count.
inline void PaletteFieldsByTraversal(State& s)
{
	if (!s.menuBarGlobal || !s.oWinParent || !s.oFirstChild || !s.oNextSibling) return;
	std::vector<uintptr_t> callers, visited;
	for (uintptr_t site : IndexSites(s.rip, s.menuBarGlobal)) {
		const uintptr_t fn = FuncOf(site);
		if (fn && std::find(callers.begin(), callers.end(), fn) == callers.end()) callers.push_back(fn);
	}
	uint32_t count = 0, list = 0;
	bool clash = false;
	auto scan = [&](uintptr_t fn, bool visitor) {
		const std::vector<Insn> body = InsnsOf(fn);
		if (body.size() > 512) return;
		bool recursive = false, first = false, next = false;
		for (const Insn& i : body) {
			if (i.Call() && i.Target() == fn) recursive = true;
			if (i.LoadQ() && i.index < 0 && i.base >= 0 && i.base < 16) {
				first |= i.disp == static_cast<int>(s.oFirstChild);
				next |= i.disp == static_cast<int>(s.oNextSibling);
			}
		}
		if (visitor && (!recursive || !first || !next)) return;
		for (auto end = body.begin(); end != body.end(); ++end) {
			const uint8_t op = end->map == 1 ? end->op - 0x10 : end->op;
			if (end->map > 1 || (op != 0x7c && op != 0x72) || end->Target() >= end->at) continue;
			const auto begin = std::find_if(body.begin(), end, [&](const Insn& i) { return i.at == end->Target(); });
			if (begin == end) continue;
			for (auto limit = begin; limit != end; ++limit) {
				if (limit->map || (limit->op != 0x3b && limit->op != 0x39) || limit->w || !limit->Mem() ||
					limit->base < 0 || limit->base >= 16 || limit->index >= 0 || limit->disp <= 0) continue;
				for (auto load = begin; load != limit; ++load) {
					if (!load->LoadQ() || load->base < 0 || load->base >= 16 || load->index >= 0 || load->disp) continue;
					const bool parent = std::any_of(load + 1, limit, [&](const Insn& i) {
						return i.base == load->reg && i.index < 0 && i.disp == static_cast<int>(s.oWinParent) &&
							((i.LoadQ()) || (!i.map && (i.op == 0x81 || i.op == 0x83) && (i.reg & 7) == 7 && !i.imm));
					});
					const bool advances = std::any_of(load + 1, limit, [&](const Insn& i) {
						return !i.map && (i.op == 0x81 || i.op == 0x83) && i.w && i.mod == 3 &&
							(i.reg & 7) == 0 && i.rm == load->base && i.imm == sizeof(uintptr_t);
					});
					if (!parent || !advances) continue;
					auto init = begin;
					while (init != body.begin()) {
						--init;
						if (IntegerDestination(*init) == load->base) break;
					}
					if (!init->Lea() || init->reg != load->base || init->base != limit->base || init->index >= 0 || init->disp <= 0) continue;
					const auto n = static_cast<uint32_t>(limit->disp), p = static_cast<uint32_t>(init->disp);
					clash |= count && (count != n || list != p);
					count = n;
					list = p;
				}
			}
		}
	};
	for (uintptr_t caller : callers) WalkAllParts(caller, [&](const Insn& i) {
		if (i.Call() && IsFuncStart(i.Target()) && std::find(visited.begin(), visited.end(), i.Target()) == visited.end()) {
			visited.push_back(i.Target());
			scan(i.Target(), true);
		}
		return true;
	});
	// Dismissing a popup also iterates detached palettes using the native bar layout.
	if (s.popupCloseFn) scan(s.popupCloseFn, false);
	if (!clash) { s.oPaletteCount = count; s.oPaletteList = list; }
}

// Each place a text (with its ending 0, and a 0 before it: the whole text,
// not the end of a longer one) is in ZBrush's image outside its code.
inline std::vector<uintptr_t> TextsInImage(const char* text)
{
	State& s = S();
	for (const auto& t : s.texts)
		if (t.first == text)
			return t.second;
	std::vector<uintptr_t> out;
	const size_t n = strlen(text) + 1;
	// Only ZBrush's initialised data (its sections' file contents, or all of a
	// section a packer fills at run time): not its code, not its zeroed data.
	for (const auto& r : s.dataRanges)
		for (uintptr_t a = r.first; a < r.second;) {
			MEMORY_BASIC_INFORMATION m;
			if (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof m) != sizeof m)
				break;
			const uintptr_t end = std::min<uintptr_t>(r.second, reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize);
			const bool readable = m.State == MEM_COMMIT && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD));
			if (readable && end - a > n + 1) {
				const char* b = reinterpret_cast<const char*>(a);
				const char* last = b + (end - a - n);
				for (const char* q = b + 1; q <= last;) {
					q = static_cast<const char*>(memchr(q, text[0], static_cast<size_t>(last - q) + 1));
					if (!q)
						break;
					if (q[-1] == 0 && memcmp(q, text, n) == 0)
						out.push_back(reinterpret_cast<uintptr_t>(q));
					++q;
				}
			}
			a = end;
		}
	s.texts.push_back({text, out});
	return out;
}


// Each instruction that loads the pointer at target (mov r64,[rip+target]).
inline std::vector<uintptr_t> LoadRefs(uintptr_t target) { return LeaRefs(target, 0x8B); }

// The document field (a pointer) whose object's field sub ZBrush reads: after
// mov r,[document]; mov r2,[r+X], an instruction reading [r2+sub]. Every
// such place must agree on X (0 otherwise). The view is the field whose zoom
// (+0x168) is read (2023: 0x318, 2027: 0x320); the composite image the one
// whose depth plane (+0x110) is read (2023: 0xA0, 2027: 0xA8).
inline uint32_t DocFieldBySub(uintptr_t doc, int32_t sub)
{
	uint32_t found = 0;
	bool clash = false;
	for (uintptr_t ref : LoadRefs(doc)) {
		const Insn first = Decode(ref);
		const int ra = first.reg;
		int rb = -1;
		int32_t x = 0;
		int n = 0;
		Walk(first.Next(), first.Next() + 0x100, [&](const Insn& i) {
			if (++n > 16)
				return false;
			if (rb < 0) {
				if (i.LoadQ() && i.base == ra && i.index < 0 && i.disp >= 0x40 && i.disp < 0x10000) {
					rb = i.reg;
					x = i.disp;
					return true;
				}
				int to, src;
				// ra overwritten before its field is read: nothing here.
				return !((i.LoadQ() || i.Lea()) && i.reg == ra) && !(RegCopy(i, to, src) && to == ra) && !i.Call();
			}
			if (i.Mem() && i.base == rb && i.disp == sub) {
				clash = clash || (found && found != static_cast<uint32_t>(x));
				found = found ? found : static_cast<uint32_t>(x);
				return false;
			}
			int to, src;
			return !((i.LoadQ() || i.Lea()) && i.reg == rb) && !(RegCopy(i, to, src) && to == rb) && !i.Call();
		});
	}
	return clash ? 0 : found;
}

// The document's busy state, which ZBrush's hotkey test reads before it
// runs an item (2023: sub_1403F9AE0, D+0x5F8; 2027: D+0x600): after mov
// r,[document], cmp dword [r+X],.. and then, within four instructions, the
// item's word at +0x1A tested for 0x800 (2023: movzx; shr 0Bh; 2027: test
// word with a register holding 800h). Every such place must agree.
inline uint32_t BusyByUse(uintptr_t doc)
{
	uint32_t found = 0;
	bool clash = false;
	for (uintptr_t ref : LoadRefs(doc)) {
		const Insn first = Decode(ref);
		const int ra = first.reg;
		int32_t x = 0;
		int after = -1, n = 0;
		bool word1a = false, has800 = false;
		Walk(first.Next(), first.Next() + 0x100, [&](const Insn& i) {
			if (++n > 12)
				return false;
			if ((!i.map && i.op >= 0xB8 && i.op <= 0xBF && i.imm == 0x800) || (!i.map && i.op == 0xC1 && i.imm == 0x0B) ||
				(!i.map && (i.op == 0xA9 || i.op == 0xF7 || i.op == 0x81) && i.imm == 0x800))
				has800 = true;
			if (after < 0) {
				const bool cmpD = !i.map && !i.w && i.pfx != 1 && (i.op == 0x39 || i.op == 0x3B || (i.op == 0x83 && (i.reg & 7) == 7)) && i.Mem() &&
					i.base == ra && i.index < 0 && i.disp >= 0x200 && i.disp < 0x4000;
				if (cmpD) {
					x = i.disp;
					after = 0;
				}
				return true;
			}
			if (++after > 4)
				return false;
			if (i.Mem() && i.disp == 0x1A && (i.pfx == 1 || (i.map == 1 && i.op == 0xB7)))
				word1a = true;
			return true;
		});
		if (!x || !word1a || !has800)
			continue;
		clash = clash || (found && found != static_cast<uint32_t>(x));
		found = found ? found : static_cast<uint32_t>(x);
	}
	return clash ? 0 : found;
}

// Each instruction in ZBrush's code that takes the address of target (lea
// r,[rip+target]), or with op 8B loads from it.
inline std::vector<uintptr_t> LeaRefs(uintptr_t target, unsigned char op)
{
	CodeIndex();
	std::vector<uintptr_t> out;
	for (uintptr_t site : IndexSites(S().rip, target)) {
		const unsigned char* q = reinterpret_cast<const unsigned char*>(site);
		// REX.W op, ModRM with RIP-relative memory: 7 bytes.
		if ((q[0] & 0xF8) == 0x48 && q[1] == op)
			out.push_back(site);
	}
	return out;
}

// A ZScript command's handler, by its name, from where ZBrush registers it
// (sub_1403BC830 and others, 2023 and 2027 alike): the name's address passed
// to the registering routine, then within its next instructions lea r,
// [handler]; mov [entry+..],r. Every registration of the name must give the
// same function (0 if none or they disagree). Survives ZBrush being built
// again (other registers, other order, AVX): ZScript's names are its
// documented interface and do not change.
inline uintptr_t ZScriptHandler(const char* name)
{
	State& s = S();
	uintptr_t found = 0;
	bool clash = false;
	for (uintptr_t text : TextsInImage(name))
		for (uintptr_t ref : LeaRefs(text)) {
			uintptr_t fn = 0, registrar = 0;
			int leaReg = -1;
			uintptr_t leaFn = 0;
			Walk(ref, ref + 0x180, [&](const Insn& i) {
				// The first call registers the name; a second call to the same
				// routine is the next command's registration.
				if (i.Call()) {
					if (!registrar)
						registrar = i.Target();
					else if (i.Target() == registrar)
						return false;
				}
				if (i.Lea() && i.base == 16 && IsFuncStart(i.Rip())) {
					leaReg = i.reg;
					leaFn = i.Rip();
					return true;
				}
				if (leaReg >= 0 && i.StoreQ() && i.reg == leaReg && i.base != 16) {
					fn = leaFn;
					return false;
				}
				// Other instructions may come between (2023: mov r8d,..), as
				// long as they leave the handler's register alone.
				int to, from;
				if (i.Call() || ((i.LoadQ() || i.LoadD() || i.Lea()) && i.reg == leaReg) || (RegCopy(i, to, from) && to == leaReg) ||
					(!i.map && i.op >= 0xB8 && i.op <= 0xBF && i.reg == leaReg))
					leaReg = -1;
				return true;
			});
			if (!fn)
				continue;
			clash = clash || (found && found != fn);
			found = found ? found : fn;
		}
	if (!found || clash) {
		s.notes += std::string(" ZScript ") + name + (clash ? ": registrations disagree;" : ": not found;");
		return 0;
	}
	return found;
}

inline uintptr_t PartStart(uintptr_t a);

// The routine ZBrush's start-up runs for an initialisation step it logs by
// name (lea rcx,[name]; call log; call step: 2023 and 2027 alike, "AWinToolTip"
// and the others). Every place must agree (0 otherwise).
inline uintptr_t InitStep(const char* name)
{
	uintptr_t found = 0;
	bool clash = false;
	for (uintptr_t text : TextsInImage(name))
		for (uintptr_t ref : LeaRefs(text)) {
			int calls = 0;
			uintptr_t step = 0;
			Walk(ref, ref + 0x40, [&](const Insn& i) {
				if (!i.map && (i.op == 0xE9 || i.op == 0xEB || i.Ret()))
					return false;  // the error path (lea rcx,[name]; jmp)
				if (i.Call() && ++calls == 2) {
					step = i.Target();
					return false;
				}
				return true;
			});
			if (!step || !IsFuncStart(step))
				continue;
			clash = clash || (found && found != step);
			found = found ? found : step;
		}
	return clash ? 0 : found;
}

// ZBrush's tooltip window, by what its set-up step does last (2023:
// sub_1414D9F00, 2027: sub_142037160, logged as "AWinToolTip"): stores the
// new window in a global, then hands it to its parent (mov [g],r; mov
// rdx,[parent]; mov rcx,[g]; call).
inline uintptr_t TooltipByInit()
{
	const uintptr_t fn = InitStep("AWinToolTip");
	if (!fn)
		return 0;
	uintptr_t stored = 0, found = 0;
	int since = 99;
	bool loaded = false;
	Walk(fn, FuncEnd(fn), [&](const Insn& i) {
		++since;
		if (i.StoreQ() && i.base == 16 && IsData(i.Rip())) {
			stored = i.Rip();
			since = 0;
			loaded = false;
		} else if (since <= 8 && i.LoadQ() && i.base == 16 && i.reg == 1 && i.Rip() == stored)
			loaded = true;
		else if (loaded && i.Call()) {
			found = stored;
			loaded = false;
		}
		return true;
	});
	return found;
}

// ZBrush's Lightbox (Jef's thumbOffGlobal), by its start-up step (logged
// "ALightBox"; 2023: sub_140571B10, 2027: sub_140A5EAB0): it makes the
// Lightbox and stores it in its one global (mov [g],rax).
inline uintptr_t LightboxByInit()
{
	const uintptr_t fn = InitStep("ALightBox");
	if (!fn)
		return 0;
	uintptr_t found = 0;
	int stores = 0;
	Walk(fn, FuncEnd(fn), [&](const Insn& i) {
		if (i.StoreQ() && i.base == 16 && IsData(i.Rip())) {
			found = i.Rip();
			++stores;
		}
		return true;
	});
	return stores == 1 ? found : 0;
}

// The projection record, by what ZBrush does with it: its routines that
// project a point (2023: sub_14095EE40) test the flags (+16) for 0x10 and
// otherwise divide by the eye distance (+12) from the centre (+0, +8):
// small functions with test byte [rip+f],10h that also read f-4, f-8 and
// f-16. Every such function must agree on the record.
inline uintptr_t ProjectionByUse()
{
	const State& s = S();
	uintptr_t found = 0;
	bool clash = false;
	for (uintptr_t a = s.codeLo; a + 7 < s.codeHi;) {
		const unsigned char* q = static_cast<const unsigned char*>(memchr(reinterpret_cast<const void*>(a), 0xF6, s.codeHi - 7 - a));
		if (!q)
			break;
		a = reinterpret_cast<uintptr_t>(q) + 1;
		if (q[1] != 0x05 || q[6] != 0x10)
			continue;
		const Insn t = Decode(reinterpret_cast<uintptr_t>(q));
		if (t.len != 7 || t.base != 16)
			continue;
		const uintptr_t f = t.Rip(), part = PartStart(t.at);
		const uintptr_t end = part ? FuncEnd(part) : 0;
		if (!end || end - part > 0x400 || !IsData(f - 16))
			continue;
		int seen = 0;
		Walk(part, end, [&](const Insn& i) {
			if (i.Mem() && i.base == 16)
				seen |= (i.Rip() == f - 4) | (i.Rip() == f - 8) << 1 | (i.Rip() == f - 16) << 2;
			return true;
		});
		if (seen != 7)
			continue;
		clash = clash || (found && found != f - 16);
		found = found ? found : f - 16;
	}
	return clash ? 0 : found;
}

// The start of the function-table entry (a function or one of its parts)
// that holds a, or 0: where instructions can be decoded from.
inline uintptr_t PartStart(uintptr_t a)
{
	const State& s = S();
	if (!s.fns || a < s.lo)
		return 0;
	const DWORD rva = static_cast<DWORD>(a - s.lo);
	DWORD lo = 0, hi = s.fnCount;
	while (lo < hi) {
		const DWORD m = (lo + hi) / 2;
		if (rva < s.fns[m].BeginAddress)
			hi = m;
		else if (rva >= s.fns[m].EndAddress)
			lo = m + 1;
		else
			return s.lo + s.fns[m].BeginAddress;
	}
	return 0;
}

// The function a is in, following chained unwind entries to the function's
// own (the parts a compiler splits off share its unwinding).
inline uintptr_t FuncOf(uintptr_t a)
{
	const State& s = S();
	for (int hop = 0; hop < 8; ++hop) {
		if (!s.fns || a < s.lo)
			return 0;
		const DWORD rva = static_cast<DWORD>(a - s.lo);
		DWORD lo = 0, hi = s.fnCount;
		const RUNTIME_FUNCTION* f = nullptr;
		while (lo < hi && !f) {
			const DWORD m = (lo + hi) / 2;
			if (rva < s.fns[m].BeginAddress)
				hi = m;
			else if (rva >= s.fns[m].EndAddress)
				lo = m + 1;
			else
				f = &s.fns[m];
		}
		if (!f)
			return 0;
		// Unwind data lies in ZBrush's image, which is all readable (no
		// VirtualQuery: it costs a millisecond, and this runs thousands of times).
		const unsigned char* u = reinterpret_cast<const unsigned char*>(s.lo + f->UnwindData);
		if (f->UnwindData + 4 > s.hi - s.lo || !((u[0] >> 3) & 4))  // UNW_FLAG_CHAININFO
			return s.lo + f->BeginAddress;
		const RUNTIME_FUNCTION* next = reinterpret_cast<const RUNTIME_FUNCTION*>(u + 4 + 2 * ((u[2] + 1) & ~1));
		if (reinterpret_cast<uintptr_t>(next + 1) > s.hi)
			return 0;
		a = s.lo + next->BeginAddress;
	}
	return 0;
}

// Each call in ZBrush's code to target (call rel32), or through the pointer
// at target (call [rip+target]) when through.
inline std::vector<uintptr_t> CallsTo(uintptr_t target, bool through)
{
	CodeIndex();
	if (!through)
		return IndexSites(S().calls, target);
	std::vector<uintptr_t> out;
	for (uintptr_t site : IndexSites(S().rip, target))
		if (reinterpret_cast<const unsigned char*>(site)[0] == 0xFF)
			out.push_back(site);
	return out;
}

// Every instruction of fn (all its parts), in order of address.
inline std::vector<Insn> InsnsOf(uintptr_t fn)
{
	std::vector<Insn> out;
	WalkAllParts(fn, [&](const Insn& i) {
		out.push_back(i);
		return true;
	});
	std::sort(out.begin(), out.end(), [](const Insn& a, const Insn& b) { return a.at < b.at; });
	return out;
}

// The flag composer's first switch is the low bit of its return value.
// Subsequent switches add other bits. Decode the interface table slot from
// the null-checked load and its use of the native switch flags.
inline uint32_t PerspectiveFlagSource(uintptr_t composer, const State& s)
{
	const Insn table = Decode(composer);
	const Insn item = Decode(table.Next());
	const Insn test = Decode(item.Next());
	const Insn branch = Decode(test.Next());
	const Insn flags = Decode(branch.Next());
	const Insn mask = Decode(flags.Next());
	if (!table.LoadQ() || table.base != 16 || table.Rip() != s.uiGlobal ||
		!item.LoadQ() || item.base != table.reg || item.index >= 0 || item.disp <= 0 || (item.disp & 7) ||
		test.map || test.op != 0x85 || test.mod != 3 || test.reg != item.reg || test.rm != item.reg ||
		!((!branch.map && branch.op == 0x74) || (branch.map == 1 && branch.op == 0x84)) ||
		flags.map != 1 || flags.op != 0xb6 || !flags.Mem() || flags.base != item.reg || flags.index >= 0 ||
		flags.disp != static_cast<int>(s.oItemFlags) ||
		mask.map || mask.op != 0x24 || mask.imm != 1 || flags.reg != 0)
		return 0;
	return static_cast<uint32_t>(item.disp);
}

// The option builder copies the flag composer's return into the first
// dword, followed by three values from that same UI table.
inline uint32_t PerspectiveOptionSource(uintptr_t options, const State& s)
{
	const uintptr_t end = FuncEnd(options);
	if (end <= options || end - options > 0x180) return 0;
	uintptr_t composer = 0;
	int output = -1, stores = 0;
	bool loadsTable = false;
	Walk(options, end, [&](const Insn& i) {
		if (i.Call()) {
			if (composer) return false;
			composer = i.Target();
		}
		if (!composer) return true;
		loadsTable |= i.LoadQ() && i.base == 16 && i.Rip() == s.uiGlobal;
		if (i.StoreD() && i.index < 0) {
			if (output < 0 && i.reg == 0 && i.disp == 0) output = i.base;
			if (i.base == output && i.disp >= 0 && i.disp <= 12 && !(i.disp & 3)) stores |= 1 << (i.disp / 4);
		}
		return !i.Ret();
	});
	return stores == 15 && loadsTable && composer >= s.codeLo && composer + 64 < s.codeHi ?
		PerspectiveFlagSource(composer, s) : 0;
}

// A wrapper used by ZBrush's projection builder takes the projection
// object, reads its flags and carries bit 0 into the options it passes on.
// Work from the already-resolved flag address to the builder and then to
// the switch that supplies the initial bit. No UI names or per-version
// locations are needed.
inline uint32_t PerspectiveItemByUse(const State& s)
{
	if (!s.projGlobal || !s.uiGlobal || !s.oItemFlags || s.rip.empty()) return 0;
	const uintptr_t flags = s.projGlobal + 16;
	uint32_t found = 0;
	std::vector<std::pair<uintptr_t, uintptr_t>> tried;
	for (uint64_t ref : s.rip) {
		const uintptr_t object = s.lo + (ref >> 32);
		if (object >= flags || flags - object >= 0x100) continue;
		const uintptr_t site = s.lo + static_cast<uint32_t>(ref);
		const Insn lea = Decode(site);
		if (!lea.Lea() || !lea.w || lea.reg != 1 || lea.base != 16 || lea.Rip() != object) continue;
		uintptr_t wrapper = 0;
		const uintptr_t part = PartStart(site);
		if (!part) continue;
		Walk(lea.Next(), std::min(FuncEnd(part), site + 0x30), [&](const Insn& i) {
			if (i.Call()) { wrapper = i.Target(); return false; }
			int dst = 0, from = 0;
			return (!RegCopy(i, dst, from) || dst != 1) &&
				(!(i.Lea() || i.LoadQ() || i.LoadD()) || i.reg != 1) && !i.Ret();
		});
		if (!wrapper || wrapper < s.codeLo || wrapper >= s.codeHi) continue;
		const auto pair = std::make_pair(object, wrapper);
		if (std::find(tried.begin(), tried.end(), pair) != tried.end()) continue;
		const uintptr_t end = FuncEnd(wrapper);
		if (end <= wrapper || end - wrapper > 0x180) continue;
		uintptr_t options = 0;
		int stackSlot = 0;
		bool readsFlags = false, setsBit = false, clearsBit = false, passesOptions = false;
		Walk(wrapper, end, [&](const Insn& i) {
			if (!options && i.base == 1 && i.index < 0 && i.disp == static_cast<int>(flags - object) &&
				(i.LoadD() || (i.map == 1 && i.op == 0xb6 && i.Mem()))) readsFlags = true;
			if (i.Call()) {
				if (options) return false;
				options = i.Target();
			}
			if (options && !i.map && i.op == 0x83 && i.Mem() && i.base == 4 && i.index < 0) {
				if ((i.reg & 7) == 1 && i.imm == 1) { setsBit = true; stackSlot = i.disp; }
				if ((i.reg & 7) == 4 && i.imm == -2 && setsBit && i.disp == stackSlot) clearsBit = true;
			}
			if (clearsBit && i.Lea() && i.w && i.reg == 9 && i.base == 4 && i.index < 0 && i.disp == stackSlot)
				passesOptions = true;
			return !i.Ret();
		});
		if (!readsFlags || !setsBit || !clearsBit || !passesOptions || !options) continue;
		// Confirm that the indexed LEA starts a real instruction.
		bool aligned = false;
		Walk(part, site + 1, [&](const Insn& i) { aligned |= i.at == site; return i.at < site; });
		if (!aligned) continue;
		tried.push_back(pair);
		const uint32_t slot = PerspectiveOptionSource(options, s);
		if (!slot) continue;
		if (found && found != slot) return 0;
		found = slot;
	}
	return found;
}

// The hook replaces one aligned eight-byte word. Both copied instructions
// must be complete and independent of the address they execute at.
inline bool CanHookScriptPointer(uintptr_t fn)
{
	if (!fn || (fn & 7) || !IsFuncStart(fn))
		return false;
	const Insn stack = Decode(fn), parent = Decode(stack.Next());
	return stack.map == 0 && stack.op == 0x83 && stack.w && stack.mod == 3 &&
		(stack.reg & 7) == 5 && stack.rm == 4 && stack.imm > 0 &&
		parent.LoadQ() && parent.base == 1 && parent.index < 0 && parent.disp > 0 &&
		parent.Next() == fn + sizeof(uint64_t);
}

struct ScriptPointerLayout {
	uintptr_t global = 0;
	uint32_t position = 0;
};

// IPress moves its internal pointer by adding the item's local position
// to its window's origin. The leaf reads that pair from its window argument
// and writes the same offsets on the shared pointer object.
inline ScriptPointerLayout ScriptPointerWrites(uintptr_t fn)
{
	if (!CanHookScriptPointer(fn))
		return {};
	const uintptr_t end = FuncEnd(fn);
	if (end - fn > 0x100)
		return {};
	uintptr_t globals[16] = {};
	uintptr_t global = 0;
	int axes[2] = {}, reads[2] = {}, writes[2] = {};
	int origins = 0, loads = 0, stores = 0;
	bool returned = false;
	Walk(fn, end, [&](const Insn& i) {
		if (i.Ret()) {
			returned = true;
			return false;
		}
		if (i.Call() || i.CallMem())
			return false;
		if (i.base == 1 && i.index < 0) {
			if (i.LoadSS() && origins < 2)
				axes[origins++] = i.disp;
			else if (i.LoadD() && loads < 2)
				reads[loads++] = i.disp;
		}
		if (i.LoadQ())
			globals[i.reg] = i.base == 16 && IsData(i.Rip()) ? i.Rip() : 0;
		if (i.StoreD() && i.base >= 0 && i.base < 16 && i.index < 0 && globals[i.base]) {
			if (stores == 2 || (global && global != globals[i.base]))
				return false;
			global = globals[i.base];
			writes[stores++] = i.disp;
		}
		return true;
	});
	if (returned && origins == 2 && axes[0] > 0 && axes[1] == axes[0] + 4 && loads == 2 && stores == 2 &&
		reads[0] > axes[1] && reads[1] == reads[0] + 4 && reads[0] == writes[0] && reads[1] == writes[1])
		return {global, static_cast<uint32_t>(reads[0])};
	return {};
}

// Follow the direct calls in IPress. The newer script handler calls a
// wrapper that looks up the named item and makes the same pointer move.
inline uintptr_t ScriptPointerByPress(uintptr_t press, uintptr_t itemLookup, ScriptPointerLayout& layout)
{
	const auto calls = InsnsOf(press);
	uintptr_t found = 0;
	bool clash = false;
	auto consider = [&](const Insn& i) {
		if (!i.Call())
			return;
		if (const auto current = ScriptPointerWrites(i.Target()); current.global) {
			clash |= found && found != i.Target();
			found = i.Target();
			layout = current;
		}
	};
	for (const Insn& i : calls)
		consider(i);
	if (!found && itemLookup) {
		for (const Insn& i : calls) {
			if (!i.Call() || !IsFuncStart(i.Target()))
				continue;
			const auto inner = InsnsOf(i.Target());
			if (std::any_of(inner.begin(), inner.end(), [&](const Insn& c) { return c.Call() && c.Target() == itemLookup; }))
				for (const Insn& c : inner)
					consider(c);
		}
	}
	return clash ? 0 : found;
}

// The native mouse dispatcher looks at the captured window first. Without
// capture it hit-tests the pointer's current position.
inline uint32_t PointerCaptureByEvent(uintptr_t fn, uint32_t position)
{
	if (!IsFuncStart(fn))
		return 0;
	uint32_t capture = 0;
	bool hitTest = false;
	Walk(fn, std::min(FuncEnd(fn), fn + 0x80), [&](const Insn& i) {
		if (!capture && i.LoadQ() && i.base == 1 && i.index < 0 && i.disp > static_cast<int>(position + 4))
			capture = static_cast<uint32_t>(i.disp);
		if (i.Lea() && i.base == 1 && i.reg == 2 && i.index < 0 && i.disp == static_cast<int>(position))
			hitTest = true;
		return !hitTest;
	});
	return hitTest ? capture : 0;
}

// Script playback writes its saved coordinates back to the pointer, then
// dispatches a mouse move. Both stores and the event must use that object.
inline uintptr_t PointerEventByRestore(const ScriptPointerLayout& layout, int& eventCode)
{
	eventCode = 0;
	uintptr_t event = 0;
	bool clash = false;
	for (uintptr_t ref : IndexSites(S().rip, layout.global)) {
		const Insn load = Decode(ref);
		if (!load.LoadQ() || load.base != 16 || load.reg == 1)
			continue;
		int coordinates = 0;
		int move = 0;
		bool noFlags = false, receiver = false;
		Walk(load.Next(), load.Next() + 0x60, [&](const Insn& i) {
			if ((i.StoreSS() || i.StoreD()) && i.base == load.reg && i.index < 0) {
				coordinates |= i.disp == static_cast<int>(layout.position) ? 1 : 0;
				coordinates |= i.disp == static_cast<int>(layout.position + 4) ? 2 : 0;
			}
			if (i.LoadQ() && i.base == 16 && i.reg == 1 && i.Rip() == layout.global)
				receiver = true;
			if (IntegerDestination(i) == 2)
				move = !i.map && i.op == 0xba && i.imm > 0 && i.imm <= INT_MAX ? static_cast<int>(i.imm) : 0;
			if (i.map == 0 && (i.op == 0x31 || i.op == 0x33) && i.mod == 3 && i.reg == 8 && i.rm == 8)
				noFlags = true;
			if (i.Call() || (i.map == 0 && i.op == 0xE9)) {
				if (coordinates == 3 && move && noFlags && receiver && PointerCaptureByEvent(i.Target(), layout.position)) {
					clash |= event && (event != i.Target() || eventCode != move);
					event = i.Target();
					eventCode = move;
				}
				return false;
			}
			return !i.CallMem() && !i.Ret();
		});
	}
	if (clash) { eventCode = 0; return 0; }
	return event;
}

// What ZBrush's Thumbnail View is drawn from. Its routine that places it
// (2023: sub_1414A2780, 2027: sub_141FFAF70) reads, from the interface
// items, the Show switch (movzx/test byte [item+1Ch], bit 0), then Size
// (cvttss2si [item+20h]) from the next item but two, later the inset switch
// (the second such byte test) and Magnify (cvttss2si [item+20h] then imul);
// it also reads the Lightbox and the document's size (+40h, +44h). The
// thumbnail's image: 2023 keeps it in a global, released (rcx = [g], edx = -1,
// call, then [g] = 0) just before the routine is called; 2027 keeps it at
// +60h of a thumbnail record (stored from a call just before the routine is
// given that record), the record at +1E8h of the canvas view (lea rcx,
// [view+1E8h] in a function that compares that register with the document's
// view field). One routine, every finding agreeing.
struct ThumbLayout {
	uint32_t show = 0, size = 0, magnify = 0, inset = 0;
	uintptr_t imageGlobal = 0;    // 2023
	uint32_t imageInView = 0;     // 2027: the image pointer at [view + this]
	uintptr_t fn = 0;
	// From the same routine: a window's position (x, y floats) and parent,
	// as it adds up the positions to the top (addss [w+P], [w+P+4]; mov w,
	// [w+Q]; test; jnz back), and the view's inner rectangle (four reads
	// off the view: 2023-2027 P 0x38, Q 0x68, rect 0x90).
	uint32_t winPos = 0, winParent = 0, viewRect = 0;
};
inline bool ThumbnailRoutineReads(ThumbLayout& t, uintptr_t ui, uintptr_t lightbox, uintptr_t doc);
inline bool ThumbnailImageFrom(ThumbLayout& t, uintptr_t doc, uint32_t oView);
inline bool ThumbnailByShape(uintptr_t ui, uintptr_t lightbox, uintptr_t doc, uint32_t oView, ThumbLayout& t)
{
	t = ThumbLayout();
	if (!ui || !lightbox || !doc || !oView)
		return false;
	auto byteBit0 = [](const Insn& j, int r) {  // movzx r,byte [r+1Ch] or test byte [r+1Ch],1
		return j.Mem() && j.base == r && j.disp == 0x1C && ((j.map == 1 && j.op == 0xB6) || (!j.map && j.op == 0xF6 && (j.reg & 7) == 0 && j.imm == 1));
	};
	auto toInt20 = [](const Insn& j, int r) {  // cvttss2si r,[r+20h]
		return j.map == 1 && j.op == 0x2C && j.pfx == 2 && j.Mem() && j.base == r && j.disp == 0x20;
	};
	// Candidates: show then size, 18h apart, within a few instructions (other
	// routines do this too: 49A8h/49C0h in 2023 and 2027).
	std::vector<ThumbLayout> cands;
	for (uintptr_t site : LoadRefs(ui)) {
		Insn i[12];
		uintptr_t at = site;
		int n = 0;
		for (; n < 12; ++n) {
			i[n] = Decode(at);
			if (!i[n].len)
				break;
			at = i[n].Next();
		}
		if (!n || !i[0].LoadQ() || i[0].base != 16)
			continue;
		const int u = i[0].reg;
		uint32_t show = 0;
		bool done = false;
		for (int k = 1; k < n && !done; ++k) {
			if (!i[k].LoadQ() || i[k].base != u || i[k].disp < 0x1000)
				continue;
			const int r = i[k].reg;
			for (int m = k + 1; m < n && m <= k + 3; ++m) {
				if (!show && byteBit0(i[m], r)) {
					show = static_cast<uint32_t>(i[k].disp);
					break;
				}
				if (show && static_cast<uint32_t>(i[k].disp) == show + 0x18 && toInt20(i[m], r)) {
					ThumbLayout c;
					c.fn = FuncOf(site);
					c.show = show;
					c.size = show + 0x18;
					if (c.fn && std::none_of(cands.begin(), cands.end(), [&](const ThumbLayout& o) { return o.fn == c.fn; }))
						cands.push_back(c);
					done = true;
					break;
				}
			}
		}
	}
	// The one that also reads the Lightbox, the document's size, an inset
	// switch and Magnify.
	for (const ThumbLayout& c : cands) {
		ThumbLayout x = c;
		if (!ThumbnailRoutineReads(x, ui, lightbox, doc))
			continue;
		if (t.fn)
			return t = ThumbLayout(), false;
		t = x;
	}
	if (!t.fn)
		return false;
	return ThumbnailImageFrom(t, doc, oView);
}

// The document's layers, by how ZBrush picks the current one: movsxd r,[D+cur]
// (D loaded from the document global), then r turned into a 16-byte step
// into an array at D+arr, however it is computed (2023: add r,r; mov
// rcx,[D+r*8+0E8h]; 2027: add r,0Fh; add r,r; mov rcx,[D+r*8], or add r,0Fh;
// shl r,4; add r,D; mov rcx,[r]). Only one such (cur, arr), found at least
// three times. The count just before cur is not looked for (ZBrush reads it
// only through other pointers): LayerDepth reads it only to check cur < count,
// and the layer it reads must still be an image.
inline bool LayersByUse(uintptr_t doc, uint32_t& cur, uint32_t& arr)
{
	cur = arr = 0;
	if (!doc)
		return false;
	std::vector<std::pair<uint64_t, int>> found;
	for (uintptr_t site : LoadRefs(doc)) {
		Insn i[20];
		uintptr_t at = site;
		int n = 0;
		for (; n < 20; ++n) {
			i[n] = Decode(at);
			if (!i[n].len)
				break;
			at = i[n].Next();
		}
		if (!n || !i[0].LoadQ() || i[0].base != 16)
			continue;
		const int D = i[0].reg;
		for (int k = 1; k < n; ++k) {
			const Insn& m = i[k];
			if (!(!m.map && m.op == 0x63 && m.w && m.Mem() && m.base == D && m.index < 0 && m.disp >= 0x100 && m.disp < 0x1000))
				continue;
			const int r = m.reg;
			int64_t mul = 1, add = 0;
			bool plusD = false;
			for (int q = k + 1; q < n && q <= k + 5; ++q) {
				const Insn& j = i[q];
				int64_t total = 0, y = 0;
				if (!j.map && (j.op == 0x83 || j.op == 0x81) && j.mod == 3 && (j.reg & 7) == 0 && j.rm == r && j.w)
					add += j.imm * mul;
				else if (!j.map && (j.op == 0x03 || j.op == 0x01) && j.mod == 3 && j.w && j.reg == r && j.rm == r)
					mul *= 2, add *= 2;
				else if (!j.map && (j.op == 0x03 || j.op == 0x01) && j.mod == 3 && j.w && (j.op == 0x03 ? j.reg : j.rm) == r && (j.op == 0x03 ? j.rm : j.reg) == D)
					plusD = true;
				else if (!j.map && j.op == 0xC1 && j.mod == 3 && (j.reg & 7) == 4 && j.rm == r && j.w)
					mul <<= j.imm, add <<= j.imm;
				else if (j.LoadQ() && j.base == D && j.index == r)
					total = mul * j.scale, y = add * j.scale + j.disp;
				else if (j.LoadQ() && j.base == r && j.index < 0 && plusD)
					total = mul, y = add + j.disp;
				else if (j.LoadQ() && j.base == r && j.index == D && j.scale == 1)
					total = mul, y = add + j.disp;
				else if ((j.modrm && j.reg == r && !(!j.map && (j.op == 0x85 || j.op == 0x3B || j.op == 0x39))) || j.Call())
					break;
				else
					continue;
				if (total) {
					if (total == 16 && y > 0 && y < static_cast<int64_t>(m.disp)) {
						const uint64_t key = static_cast<uint64_t>(m.disp) << 32 | static_cast<uint32_t>(y);
						auto it = std::find_if(found.begin(), found.end(), [&](const auto& f) { return f.first == key; });
						if (it == found.end())
							found.push_back({key, 1});
						else
							++it->second;
					}
					break;
				}
			}
		}
	}
	// One way only (2023 and 2027 each show exactly one, three times).
	if (found.size() != 1 || found[0].second < 3)
		return false;
	cur = static_cast<uint32_t>(found[0].first >> 32);
	arr = static_cast<uint32_t>(found[0].first);
	return true;
}

// ThumbnailByShape's check of a candidate routine: in it, the inset switch
// (a second byte test at +1Ch), Magnify (cvttss2si [item+20h]; imul), the
// Lightbox global and the document's size (+40h, +44h).
inline bool ThumbnailRoutineReads(ThumbLayout& t, uintptr_t ui, uintptr_t lightbox, uintptr_t doc)
{
	auto byteBit0 = [](const Insn& j, int r) {
		return j.Mem() && j.base == r && j.disp == 0x1C && ((j.map == 1 && j.op == 0xB6) || (!j.map && j.op == 0xF6 && (j.reg & 7) == 0 && j.imm == 1));
	};
	auto toInt20 = [](const Insn& j, int r) {
		return j.map == 1 && j.op == 0x2C && j.pfx == 2 && j.Mem() && j.base == r && j.disp == 0x20;
	};
	const std::vector<Insn> f = InsnsOf(t.fn);
	// The parents loop and the view's inner rectangle.
	for (size_t k = 0; k + 2 < f.size(); ++k) {
		const Insn& i = f[k];
		const int r = i.reg;
		if (!t.winParent && i.LoadQ() && i.base == r && i.index < 0 && i.disp >= 0x20 && i.disp < 0x400) {
			const Insn& tst = f[k + 1];
			const Insn& j = f[k + 2];
			const bool test = !tst.map && tst.op == 0x85 && tst.mod == 3 && tst.reg == r && tst.rm == r;
			const uintptr_t back = !j.map && j.op == 0x75 ? j.Target() : j.map == 1 && j.op == 0x85 ? j.Target() : 0;
			if (test && back && back < i.at) {
				int32_t x = 0;
				bool y = false;
				for (const Insn& a : f)
					if (a.at >= back && a.at < i.at && a.map == 1 && a.op == 0x58 && a.pfx == 2 && a.Mem() && a.base == r) {
						if (!x || a.disp < x)
							x = a.disp;
						y = y || a.disp == x + 4;
					}
				for (const Insn& a : f)  // y may come before x
					if (a.at >= back && a.at < i.at && a.map == 1 && a.op == 0x58 && a.Mem() && a.base == r && a.disp == x + 4)
						y = true;
				if (x > 0 && y) {
					t.winPos = static_cast<uint32_t>(x);
					t.winParent = static_cast<uint32_t>(i.disp);
				}
			}
		}
		if (!t.viewRect && (i.LoadD() || i.LoadSS()) && i.base >= 0 && i.base < 16 && i.base != 4 && i.base != 5 && i.index < 0 && i.disp >= 0x40 && i.disp < 0x400) {
			int seen = 1;
			for (size_t m = k + 1; m < f.size() && m <= k + 12; ++m)
				if ((f[m].LoadD() || f[m].LoadSS()) && f[m].base == i.base && f[m].disp == i.disp + 4 * seen)
					++seen;
			if (seen >= 4)
				t.viewRect = static_cast<uint32_t>(i.disp);
		}
	}
	uintptr_t global[16] = {};
	bool lb = false;
	int docSize = 0;
	for (size_t k = 0; k < f.size(); ++k) {
		const Insn& i = f[k];
		int to, src;
		if (i.LoadQ() && i.base == 16) {
			lb = lb || i.Rip() == lightbox;
			global[i.reg & 15] = i.Rip();
			continue;
		}
		if (i.LoadQ() && i.base >= 0 && i.base < 16 && global[i.base] == ui && i.disp >= 0x1000 &&
			static_cast<uint32_t>(i.disp) != t.show && static_cast<uint32_t>(i.disp) != t.size) {
			for (size_t m = k + 1; m < f.size() && m <= k + 3; ++m) {
				if (byteBit0(f[m], i.reg)) {
					if (t.inset && t.inset != static_cast<uint32_t>(i.disp))
						return false;
					t.inset = static_cast<uint32_t>(i.disp);
					break;
				}
				if (toInt20(f[m], i.reg) && m + 1 < f.size() && f[m + 1].map == 1 && f[m + 1].op == 0xAF) {
					if (t.magnify && t.magnify != static_cast<uint32_t>(i.disp))
						return false;
					t.magnify = static_cast<uint32_t>(i.disp);
					break;
				}
			}
		}
		if (i.map == 1 && i.op == 0x2C && i.Mem() && i.base >= 0 && i.base < 16 && global[i.base] == doc)
			docSize |= (i.disp == 0x40) | (i.disp == 0x44) << 1;
		if (RegCopy(i, to, src))
			global[to & 15] = global[src & 15];
		else if (i.Call())
			std::fill(std::begin(global), std::end(global), 0);
		else if ((i.LoadQ() || i.Lea()) && i.reg < 16)
			global[i.reg] = 0;
	}
	return lb && docSize == 3 && t.inset && t.magnify && t.winPos && t.winParent && t.viewRect;
}

// ThumbnailByShape's image: where each caller of the routine gets it just
// before the call (a released global, or a record's field in the view).
inline bool ThumbnailImageFrom(ThumbLayout& t, uintptr_t doc, uint32_t oView)
{
	bool clash = false;
	uint32_t record = 0, inRecord = 0;
	for (uintptr_t call : CallsTo(t.fn)) {
		const uintptr_t caller = FuncOf(call);
		const std::vector<Insn> c = caller ? InsnsOf(caller) : std::vector<Insn>();
		size_t at = 0;
		while (at < c.size() && c[at].at != call)
			++at;
		if (at == c.size())
			continue;
		// rcx at the call: which register it was copied from, or lea rcx,[r+o].
		int rcxFrom = -1;
		uint32_t rcxLea = 0;
		int rcxLeaBase = -1;
		for (size_t k = at; k-- > 0 && k + 10 > at;) {
			int to, src;
			if (RegCopy(c[k], to, src) && to == 1) {
				rcxFrom = src;
				break;
			}
			if (c[k].Lea() && c[k].reg == 1 && c[k].base >= 0 && c[k].base < 16) {
				rcxLeaBase = c[k].base;
				rcxLea = static_cast<uint32_t>(c[k].disp);
				break;
			}
			if (c[k].Call() || (c[k].LoadQ() && c[k].reg == 1))
				break;
		}
		for (size_t k = at; k-- > 0 && k + 8 > at;) {
			const Insn& i = c[k];
			// 2023: mov qword [rip+g],0 (or a zero register) after call with rcx = [g], edx = -1.
			if (!i.map && (i.op == 0xC7 || i.op == 0x89) && i.w && i.base == 16 && IsData(i.Rip()) && (i.op == 0x89 || i.imm == 0) && k >= 3 &&
				c[k - 1].Call()) {
				bool rcx = false, edx = false;
				for (size_t m = k - 1; m-- > 0 && m + 6 > k;) {
					rcx = rcx || (c[m].LoadQ() && c[m].reg == 1 && c[m].base == 16 && c[m].Rip() == i.Rip());
					edx = edx || (!c[m].map && c[m].op == 0xBA && c[m].imm == -1) || (!c[m].map && c[m].op == 0x83 && c[m].mod == 3 && (c[m].reg & 7) == 1 && c[m].rm == 2 && c[m].imm == -1);
				}
				if (rcx && edx) {
					clash = clash || (t.imageGlobal && t.imageGlobal != i.Rip());
					t.imageGlobal = i.Rip();
					break;
				}
			}
			// 2027: mov [r+o],rax just after a call (one instruction may be
			// between), rcx = r at the routine's call.
			if (i.StoreQ() && i.reg == 0 && rcxFrom >= 0 && i.base == rcxFrom && i.base != 4 && i.base != 5 && i.disp > 0 && k >= 2 &&
				(c[k - 1].Call() || (c[k - 2].Call() && c[k - 1].reg != 0))) {
				clash = clash || (inRecord && inRecord != static_cast<uint32_t>(i.disp));
				inRecord = static_cast<uint32_t>(i.disp);
				break;
			}
		}
		// 2027: lea rcx,[view+o], where view is compared with the document's view field.
		if (rcxLeaBase >= 0 && rcxLea >= 0x40 && rcxLea < 0x10000) {
			uintptr_t g[16] = {};
			bool isView = false;
			for (const Insn& i : c) {
				int to, src;
				if (i.LoadQ() && i.base == 16)
					g[i.reg & 15] = i.Rip();
				else if (!i.map && (i.op == 0x3B || i.op == 0x39) && i.w && i.Mem() && i.base >= 0 && i.base < 16 && g[i.base] == doc &&
					static_cast<uint32_t>(i.disp) == oView && i.reg == rcxLeaBase)
					isView = true;
				if (RegCopy(i, to, src))
					g[to & 15] = g[src & 15];
				else if (i.Call())
					std::fill(std::begin(g), std::end(g), 0);
				else if ((i.LoadQ() || i.Lea()) && i.base != 16 && i.reg < 16)
					g[i.reg] = 0;
			}
			if (isView) {
				clash = clash || (record && record != rcxLea);
				record = rcxLea;
			}
		}
	}
	if (clash || (t.imageGlobal && (record || inRecord)))
		return t = ThumbLayout(), false;
	if (!t.imageGlobal && record && inRecord)
		t.imageInView = record + inRecord;
	return t.imageGlobal || t.imageInView;
}

// The address of ZBrush's import slot for a function of a system DLL, by
// its import table's names (or, in a running ZBrush whose table kept no
// names, the slot that holds the function's address). 0 if none.
inline uintptr_t ImportSlot(const char* dll, const char* name)
{
	const State& s = S();
	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(s.lo);
	const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(s.lo + dos->e_lfanew);
	const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir.VirtualAddress || !dir.Size)
		return 0;
	HMODULE mod = GetModuleHandleA(dll);
	const uintptr_t real = mod ? reinterpret_cast<uintptr_t>(GetProcAddress(mod, name)) : 0;
	for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(s.lo + dir.VirtualAddress); Readable(d, sizeof *d) && d->Name; ++d) {
		const char* dn = reinterpret_cast<const char*>(s.lo + d->Name);
		if (!Readable(dn, 1) || _stricmp(dn, dll) != 0)
			continue;
		const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(s.lo + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
		const auto* slots = reinterpret_cast<const IMAGE_THUNK_DATA*>(s.lo + d->FirstThunk);
		for (int k = 0; k < 65536 && Readable(&names[k], 8) && names[k].u1.AddressOfData; ++k) {
			const ULONGLONG v = names[k].u1.AddressOfData;
			if (real && slots[k].u1.Function == real)
				return reinterpret_cast<uintptr_t>(&slots[k]);
			if (!(v >> 63) && v < nt->OptionalHeader.SizeOfImage) {
				const char* fn = reinterpret_cast<const char*>(s.lo + v + 2);
				if (Readable(fn, strlen(name) + 1) && strcmp(fn, name) == 0)
					return reinterpret_cast<uintptr_t>(&slots[k]);
			}
		}
	}
	return 0;
}

// The global ZBrush passes (rcx, loaded just before: mov rcx,[rip+g]) to
// each call of fn, when they all agree; 0 otherwise.
inline uintptr_t FirstArgGlobal(uintptr_t fn)
{
	uintptr_t found = 0;
	bool clash = false;
	for (uintptr_t call : CallsTo(fn)) {
		uintptr_t rcx = 0;
		// Decoded from the part's start (an instruction boundary), up to the
		// call: what rcx last got.
		Walk(PartStart(call), call + 1, [&](const Insn& i) {
			if (i.at == call)
				return false;
			int to, src;
			if (i.LoadQ() && i.reg == 1)
				rcx = i.base == 16 && IsData(i.Rip()) ? i.Rip() : 0;
			else if (i.Call() || (RegCopy(i, to, src) && to == 1) || (i.Lea() && i.reg == 1))
				rcx = 0;
			return true;
		});
		if (!rcx)
			continue;
		clash = clash || (found && found != rcx);
		found = found ? found : rcx;
	}
	return clash ? 0 : found;
}

// ZBrush's window image, by what it is: the image ZBrush's own drawing hands
// to SetDIBitsToDevice. The routines that call it are found; the global
// passed to them (mov rcx,[g]; call routine) is the window image. 2023's
// byte pattern finds the same global; this finds it in any build.
// ZBrush's import slots for SetDIBitsToDevice: its import table's, or (a
// packed ZBrush, 2023) each pointer to the function outside its code.
inline std::vector<uintptr_t> BlitSlots()
{
	std::vector<uintptr_t> slots;
	if (const uintptr_t slot = ImportSlot("gdi32.dll", "SetDIBitsToDevice"))
		slots.push_back(slot);
	// A packed ZBrush (2023) keeps its real import slots out of its import
	// table: in a running one, each pointer to the function outside its code
	// (as HookImport finds them).
	HMODULE gdi = GetModuleHandleA("gdi32.dll");
	const uintptr_t real = gdi ? reinterpret_cast<uintptr_t>(GetProcAddress(gdi, "SetDIBitsToDevice")) : 0;
	const State& s = S();
	if (slots.empty() && real)
		for (uintptr_t a = s.lo; a < s.hi;) {
			MEMORY_BASIC_INFORMATION m;
			if (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof m) != sizeof m)
				break;
			const uintptr_t end = std::min<uintptr_t>(s.hi, reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize);
			if (m.State == MEM_COMMIT && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
				for (uintptr_t q = (a + 7) & ~uintptr_t(7); q + 8 <= end; q += 8)
					if ((q < s.codeLo || q >= s.codeHi) && *reinterpret_cast<const uintptr_t*>(q) == real)
						slots.push_back(q);
			a = end;
		}
	return slots;
}

inline uintptr_t WindowImageByBlit()
{
	uintptr_t found = 0;
	bool clash = false;
	for (uintptr_t slot : BlitSlots())
	for (uintptr_t site : CallsTo(slot, true)) {
		const uintptr_t fn = FuncOf(site);
		const uintptr_t g = fn ? FirstArgGlobal(fn) : 0;
		if (!g)
			continue;
		clash = clash || (found && found != g);
		found = found ? found : g;
	}
	return clash ? 0 : found;
}

// The most voted key, when it has at least min votes and no other has as
// many; else 0.
inline uint64_t Winner(const std::vector<std::pair<uint64_t, int>>& votes, int min = 1)
{
	uint64_t best = 0;
	int most = 0, tie = 0;
	for (const auto& v : votes)
		if (v.second > most) {
			tie = most;
			most = v.second;
			best = v.first;
		} else
			tie = std::max(tie, v.second);
	return most >= min && most > tie ? best : 0;
}
inline void Vote(std::vector<std::pair<uint64_t, int>>& votes, uint64_t key)
{
	auto it = std::find_if(votes.begin(), votes.end(), [&](const auto& v) { return v.first == key; });
	if (it == votes.end())
		votes.push_back({key, 1});
	else
		++it->second;
}

// ZBrush's image object (the window image, the canvas and its planes; its
// windows are images too), as its own routines that hand an image to
// SetDIBitsToDevice read it to fill the bitmap's header (2023, 2025 and
// 2027 alike): the size as two floats made integers (cvttss2si [img+S],
// [img+S+4]), the rectangle drawn as four floats (S+8...), the bits per
// pixel as a word (movzx [img+B]), and the pixels' holder (lea or mov
// rcx,[img+H], then the pixels at [holder+D]). The bytes per row: the
// routine that divides it by the bits per pixel / 8 (mov r,[rcx+B]; mov
// eax,[rcx+R]; sar r,3; cdq; idiv r). 2023-2027: size 0x40, rect 0x48,
// holder 0x90, pixels 0x40, bits 0xA0, row 0xA4. Each the one most found.
struct ImageLayout {
	uint32_t size = 0, rect = 0, holder = 0, pixels = 0, bpp = 0, stride = 0;
};
inline bool ImageLayoutByBlit(ImageLayout& L)
{
	L = ImageLayout();
	const State& s = S();
	std::vector<uintptr_t> fns;
	for (uintptr_t slot : BlitSlots())
		for (uintptr_t site : CallsTo(slot, true)) {
			const uintptr_t fn = FuncOf(site);
			if (fn && std::find(fns.begin(), fns.end(), fn) == fns.end())
				fns.push_back(fn);
		}
	std::vector<std::pair<uint64_t, int>> size, rect, bpp;
	auto field = [](const Insn& i) { return i.Mem() && i.base >= 0 && i.base < 16 && i.base != 4 && i.base != 5 && i.index < 0 && i.disp >= 0x10 && i.disp < 0x400; };
	std::vector<std::vector<Insn>> bodies;
	std::vector<std::vector<int>> imgRegs;  // per routine: the registers its image is read through
	for (uintptr_t fn : fns) {
		bodies.push_back(InsnsOf(fn));
		const std::vector<Insn>& f = bodies.back();
		std::vector<std::pair<int, int32_t>> ints, floats;  // (base, disp)
		for (size_t k = 0; k < f.size(); ++k) {
			const Insn& i = f[k];
			if (!field(i))
				continue;
			if (i.map == 1 && i.op == 0x2C && i.pfx == 2)
				ints.push_back({i.base, i.disp});
			else if (i.LoadSS() || i.LoadD())
				floats.push_back({i.base, i.disp});
			else if (i.map == 1 && i.op == 0xB7)
				Vote(bpp, static_cast<uint32_t>(i.disp));
		}
		auto has = [](const std::vector<std::pair<int, int32_t>>& v, int b, int32_t d) {
			return std::find(v.begin(), v.end(), std::make_pair(b, d)) != v.end();
		};
		for (const auto& x : ints)
			if (has(ints, x.first, x.second + 4))
				Vote(size, static_cast<uint32_t>(x.second));
		imgRegs.emplace_back();
		for (const auto& x : floats)
			if (has(floats, x.first, x.second + 4) && has(floats, x.first, x.second + 8) && has(floats, x.first, x.second + 12)) {
				Vote(rect, static_cast<uint32_t>(x.second));
				imgRegs.back().push_back(x.first);
			}
	}
	L.size = static_cast<uint32_t>(Winner(size));
	L.rect = static_cast<uint32_t>(Winner(rect));
	L.bpp = static_cast<uint32_t>(Winner(bpp));
	if (!L.size || L.rect < L.size + 8 || !L.bpp)
		return L = ImageLayout(), false;
	// The pixels: each routine locks the image's pixel holder (2023
	// sub_14098C8D0, 2027 sub_140F24760), which keeps rcx (mov S,rcx), gets
	// the pixels from the holder's own routine and stores them (call ..; mov
	// [S+D],rax), then returns them (mov rax,[S+D]; ...; ret). D: the pixels.
	auto lockField = [&](uintptr_t fn) -> uint32_t {
		const std::vector<Insn> f = InsnsOf(fn);
		int saved = -1;
		uint32_t stored = 0;
		for (size_t k = 0; k < f.size() && k < 120; ++k) {
			const Insn& i = f[k];
			if (saved < 0 && !i.map && i.w && i.mod == 3 && ((i.op == 0x8B && i.rm == 1) || (i.op == 0x89 && i.reg == 1)))
				saved = i.op == 0x8B ? i.reg : i.rm;
			else if (saved >= 0 && k && i.StoreQ() && i.reg == 0 && i.base == saved && i.disp > 0 && i.disp < 0x400 &&
				(f[k - 1].Call() || (!f[k - 1].map && f[k - 1].op == 0xFF && (f[k - 1].reg & 7) == 2)))
				stored = static_cast<uint32_t>(i.disp);
			else if (stored && i.LoadQ() && i.reg == 0 && i.base == saved && static_cast<uint32_t>(i.disp) == stored)
				for (size_t m = k + 1; m < f.size() && m <= k + 6; ++m)
					if (f[m].Ret())
						return stored;
		}
		return 0;
	};
	// The holder: the field whose value goes to the lock as rcx straight
	// from the image (mov rcx,[img+H]; call lock, or lea r,[img+H] ... mov
	// rcx,[r]; call lock), img being a register the routine reads the
	// image's rectangle through. A copy pending at another field (2023-2027
	// +0x98, its holder at its +0x40) goes through another register, so it
	// never counts. Every such call must agree, or none is used.
	uint32_t holder = 0, pixels = 0;
	bool clash = false;
	for (size_t r = 0; r < bodies.size(); ++r) {
		const std::vector<Insn>& f = bodies[r];
		auto isImg = [&](int reg) { return std::find(imgRegs[r].begin(), imgRegs[r].end(), reg) != imgRegs[r].end(); };
		// Which registers hold lea [img+H] (H, or 0): along the code, and as
		// it was where a jump to an address left from.
		std::array<uint32_t, 16> leaOf = {};
		std::vector<std::pair<uintptr_t, std::array<uint32_t, 16>>> atTarget;
		for (size_t k = 0; k + 1 < f.size(); ++k) {
			const Insn& i = f[k];
			for (const auto& t : atTarget)
				if (t.first == i.at)
					for (int g = 0; g < 16; ++g)
						if (!leaOf[g])
							leaOf[g] = t.second[g];
			const Insn& n = f[k + 1];
			// mov rcx,[img+H] or mov rcx,[r] (r = lea [img+H]) right before a call.
			if (i.LoadQ() && i.reg == 1 && i.index < 0 && n.Call()) {
				const uint32_t h = i.base >= 0 && i.base < 16 && isImg(i.base) && i.disp > 0 && i.disp < 0x400 ? static_cast<uint32_t>(i.disp)
					: i.base >= 0 && i.base < 16 && i.disp == 0 ? leaOf[i.base] : 0;
				if (h)
					if (const uint32_t d = lockField(n.Target())) {
						clash = clash || (holder && (holder != h || pixels != d));
						holder = h;
						pixels = d;
					}
			}
			if ((!i.map && (i.op == 0xEB || i.op == 0xE9 || (i.op >= 0x70 && i.op <= 0x7F))) || (i.map == 1 && i.op >= 0x80 && i.op <= 0x8F))
				atTarget.push_back({i.Target(), leaOf});
			// What this instruction writes.
			if (i.Lea() && i.base >= 0 && i.base < 16 && i.index < 0 && isImg(i.base) && i.disp > 0 && i.disp < 0x400)
				leaOf[i.reg & 15] = static_cast<uint32_t>(i.disp);
			else if (!i.map && i.w && i.mod == 3 && i.op == 0x8B)
				leaOf[i.reg & 15] = leaOf[i.rm & 15];
			else if (!i.map && i.w && i.mod == 3 && i.op == 0x89)
				leaOf[i.rm & 15] = leaOf[i.reg & 15];
			else if (i.Call() || i.CallMem() || (!i.map && i.op == 0xFF && (i.reg & 7) == 2)) {
				for (int g : {0, 1, 2, 8, 9, 10, 11})
					leaOf[g] = 0;
			} else if (!i.map && i.modrm && !(i.op == 0x39 || i.op == 0x3B || i.op == 0x84 || i.op == 0x85 || i.op == 0x38 || i.op == 0x3A ||
						 ((i.op == 0x80 || i.op == 0x81 || i.op == 0x83) && (i.reg & 7) == 7))) {
				if (i.mod == 3 || i.op == 0x8B || i.op == 0x8D || i.op == 0x03 || i.op == 0x2B || i.op == 0x0B || i.op == 0x23 || i.op == 0x33 ||
					i.op == 0x63 || i.op == 0x69 || i.op == 0x6B)
					leaOf[i.reg & 15] = 0;
				if (i.mod == 3)
					leaOf[i.rm & 15] = 0;
			} else if (!i.map && !i.modrm && i.op >= 0xB8 && i.op <= 0xBF)
				leaOf[i.reg & 15] = 0;
			else if (i.map && i.modrm && (i.mod == 3 || (i.map == 1 && ((i.op >= 0x40 && i.op <= 0x4F) || i.op == 0xAF || i.op == 0xB6 || i.op == 0xB7 || i.op == 0xBE || i.op == 0xBF))))
				leaOf[i.reg & 15] = 0;
		}
	}
	if (clash || !holder || !pixels)
		return L = ImageLayout(), false;
	L.holder = holder;
	L.pixels = pixels;
	// The bytes per row: ... mov r,[rcx+bpp]; mov eax,[rcx+R] (either order);
	// sar r,3; cdq; idiv r.
	std::vector<std::pair<uint64_t, int>> stride;
	for (uintptr_t a = s.codeLo; a + 8 < s.codeHi;) {
		const unsigned char* q = static_cast<const unsigned char*>(memchr(reinterpret_cast<const void*>(a), 0x99, s.codeHi - 8 - a));
		if (!q)
			break;
		a = reinterpret_cast<uintptr_t>(q) + 1;
		if (q[-1] != 3 || q[-3] != 0xC1 || (q[-2] & 0xF8) != 0xF8)  // sar r32,3 right before cdq
			continue;
		const int sarReg = (q[-2] & 7) | ((q[-4] & 0xF1) == 0x41 ? 8 : 0);
		const uintptr_t part = PartStart(reinterpret_cast<uintptr_t>(q));
		if (!part || reinterpret_cast<uintptr_t>(q) - part > 0x2000)
			continue;
		Insn last[3];
		int n = 0;
		Walk(part, reinterpret_cast<uintptr_t>(q) - 3, [&](const Insn& i) {
			last[0] = last[1];
			last[1] = last[2];
			last[2] = i;
			++n;
			return true;
		});
		const Insn idiv = Decode(reinterpret_cast<uintptr_t>(q) + 1);
		if (n < 2 || idiv.map || idiv.op != 0xF7 || (idiv.reg & 7) != 7 || idiv.rm != sarReg)
			continue;
		for (int x = 1; x <= 2; ++x) {
			const Insn& b = last[x], &other = last[x == 1 ? 2 : 1];
			if (b.LoadD() && b.reg == sarReg && b.disp == static_cast<int32_t>(L.bpp) && other.LoadD() && other.reg == 0 && other.base == b.base)
				Vote(stride, static_cast<uint32_t>(other.disp));
		}
	}
	L.stride = static_cast<uint32_t>(Winner(stride));
	if (!L.stride)
		return L = ImageLayout(), false;
	return true;
}

// An interface item's record and flags, as ZBrush's hotkey test reads them
// (2023 sub_1403F9AE0, 2027 sub_1408E6550): mov r,[window+R]; movzx e,byte
// [r+F]; and al,28h (its "can run" bits). 2023-2027: R 0xA8, F 0x1C. The
// (R, F) found most; F must also be the flags byte of the most such tests.
inline bool ItemFieldsByUse(uint32_t& record, uint32_t& flags)
{
	record = flags = 0;
	const State& s = S();
	std::vector<std::pair<uint64_t, int>> both, alone;
	for (uintptr_t a = s.codeLo; a + 2 < s.codeHi;) {
		const unsigned char* q = static_cast<const unsigned char*>(memchr(reinterpret_cast<const void*>(a), 0x24, s.codeHi - 2 - a));
		if (!q)
			break;
		a = reinterpret_cast<uintptr_t>(q) + 1;
		if (q[1] != 0x28)
			continue;
		// 24 28 is also [rsp+28h]'s encoding, everywhere: only one with the
		// movzx (0F B6) the test needs among the bytes just before it (four
		// instructions back at most) is decoded.
		const uintptr_t at = reinterpret_cast<uintptr_t>(q);
		bool movzx = false;
		for (int b = 3; b <= 40 && !movzx && at - b >= s.codeLo; ++b)
			movzx = q[-b] == 0x0F && q[-b + 1] == 0xB6;
		if (!movzx)
			continue;
		const uintptr_t part = PartStart(at);
		if (!part || at - part > 0x4000)
			continue;
		Insn last[5];
		bool aligned = false;
		Walk(part, at + 1, [&](const Insn& i) {
			if (i.at == at) {
				aligned = true;
				return false;
			}
			for (int k = 0; k < 4; ++k)
				last[k] = last[k + 1];
			last[4] = i;
			return true;
		});
		if (!aligned)
			continue;
		int k = 4;
		while (k >= 0 && !(last[k].map == 1 && last[k].op == 0xB6 && last[k].Mem() && last[k].index < 0 && last[k].disp > 0 && last[k].disp < 0x100))
			--k;
		if (k < 0 || k < 2)
			continue;
		const Insn& fl = last[k];
		Vote(alone, static_cast<uint32_t>(fl.disp));
		for (int m = k - 1; m >= 0; --m)
			if (last[m].LoadQ() && last[m].reg == fl.base && last[m].index < 0 && last[m].base != 16 && last[m].disp >= 0x20 && last[m].disp < 0x400) {
				Vote(both, static_cast<uint64_t>(last[m].disp) << 32 | static_cast<uint32_t>(fl.disp));
				break;
			}
	}
	const uint64_t w = Winner(both, 2);
	if (!w || static_cast<uint32_t>(w) != static_cast<uint32_t>(Winner(alone, 3)))
		return false;
	record = static_cast<uint32_t>(w >> 32);
	flags = static_cast<uint32_t>(w);
	return true;
}

// ZBrush builds an item path by reading each ancestor's item record,
// then its title string, then adding the text offset used by IPress.
// Only accept a unique chain of loads verified against both known fields.
inline uint32_t ItemTitleByUse(const State& s)
{
	if (!s.itemPathFn || !s.oItemRecord || !s.cmdTextAt) return 0;
	struct Source { bool record = false; uint32_t title = 0; };
	Source regs[16] = {};
	uintptr_t expected = 0;
	uint32_t found = 0;
	bool clash = false;
	WalkAllParts(s.itemPathFn, [&](const Insn& i) {
		if (i.at != expected || (!i.map && (i.op == 0xe9 || i.op == 0xeb)) || i.Ret())
			for (auto& source : regs) source = {};
		expected = i.Next();
		int to, from;
		uint32_t title = 0;
		if (i.Lea() && i.w && i.base >= 0 && i.base < 16 && i.index < 0 && i.disp == static_cast<int>(s.cmdTextAt))
			title = regs[i.base].title;
		if (!i.map && (i.op == 0x81 || i.op == 0x83) && i.mod == 3 && i.w && (i.reg & 7) == 0 && i.imm == s.cmdTextAt)
			title = regs[i.rm].title;
		if (title) {
			clash |= found && found != title;
			found = title;
		}
		if (i.Call() || IndirectCall(i)) {
			for (int reg : {0, 1, 2, 8, 9, 10, 11}) regs[reg] = {};
		} else if (RegCopy(i, to, from)) {
			regs[to] = regs[from];
		} else if (i.LoadQ() && i.base >= 0 && i.base < 16 && i.index < 0 && i.disp > 0) {
			regs[i.reg] = regs[i.base].record ? Source{false, static_cast<uint32_t>(i.disp)} :
				Source{i.disp == static_cast<int>(s.oItemRecord), 0};
		} else if (const int reg = IntegerDestination(i); reg >= 0) {
			regs[reg] = {};
		}
		return true;
	});
	return clash ? 0 : found;
}

// The document global and the camera's position and scale offsets, from
// ZScript's TransformGet (it returns them: position x y z, then scale x y
// z): its first global whose fields it reads as floats, the first six
// different ones being o, o+4, o+8 and o2, o2+4, o2+8 in any order (2025
// reads the position's x last), the position below the scale, as
// TransformGet returns them. 2023: 0x858 and 0x870; 2025: 0x868 and 0x880;
// 2027: 0x870 and 0x888.
inline bool FromTransformGet(uintptr_t& doc, uint32_t& pos, uint32_t& scale)
{
	const uintptr_t fn = ZScriptHandler("TransformGet");
	if (!fn)
		return false;
	uintptr_t global[16] = {};
	uintptr_t g = 0;
	int32_t d[6];
	int n = 0;
	Walk(fn, FuncEnd(fn), [&](const Insn& i) {
		int to, from;
		if (i.LoadQ() && i.base == 16 && IsData(i.Rip()))
			global[i.reg & 15] = i.Rip();
		else if (i.LoadSS() && i.base >= 0 && i.base < 16 && global[i.base] && (!g || global[i.base] == g)) {
			g = global[i.base];
			if (std::find(d, d + n, i.disp) == d + n)
				d[n++] = i.disp;
			return n < 6;
		} else if (RegCopy(i, to, from))
			global[to & 15] = global[from & 15];
		else if (i.Call())
			global[0] = global[1] = global[2] = global[8] = global[9] = global[10] = global[11] = 0;
		else if ((i.LoadQ() || i.Lea()) && i.reg < 16)
			global[i.reg] = 0;
		return true;
	});
	if (n < 6)
		return false;
	std::sort(d, d + 6);
	if (d[0] < 0x100 || d[1] != d[0] + 4 || d[2] != d[0] + 8 || d[4] != d[3] + 4 || d[5] != d[3] + 8 || d[3] < d[2] + 4)
		return false;
	doc = g;
	pos = static_cast<uint32_t>(d[0]);
	scale = static_cast<uint32_t>(d[3]);
	return true;
}

// How a ZScript command's handler gets its item path, read from IPress's own
// first instructions: mov r,[cmd+P] (cmd its first argument, rcx, or a copy),
// then add r,O or lea r2,[r+O]: the path is the text at [cmd+P]+O. 2023 and
// 2027: P 0xB0, O 0x1C. Jef builds such a command for IPress only when
// IPress itself reads it this way.
inline bool CommandPath(uintptr_t handler, uint32_t& ptrAt, uint32_t& textAt)
{
	bool arg[16] = {};
	arg[1] = true;  // rcx
	// Registers holding the field's address (2025's IUnPress: lea rsi,
	// [cmd+0B0h]; mov rcx,[rsi]): its offset.
	uint32_t fieldAt[16] = {};
	int r = -1;
	ptrAt = textAt = 0;
	Walk(handler, std::min<uintptr_t>(FuncEnd(handler), handler + 0x80), [&](const Insn& i) {
		int to, from;
		if (r < 0) {
			if (RegCopy(i, to, from)) {
				arg[to & 15] = arg[from & 15];
				fieldAt[to & 15] = fieldAt[from & 15];
				return true;
			}
			if (i.Lea() && i.reg < 16 && i.base >= 0 && i.base < 16 && arg[i.base] && i.index < 0 && i.disp >= 0x40 && i.disp < 0x1000) {
				fieldAt[i.reg] = static_cast<uint32_t>(i.disp);
				arg[i.reg] = false;
				return true;
			}
			if (i.LoadQ() && i.base >= 0 && i.base < 16 && arg[i.base] && i.index < 0 && i.disp >= 0x40 && i.disp < 0x1000) {
				r = i.reg;
				ptrAt = static_cast<uint32_t>(i.disp);
			} else if (i.LoadQ() && i.base >= 0 && i.base < 16 && fieldAt[i.base] && i.index < 0 && i.disp == 0) {
				r = i.reg;
				ptrAt = fieldAt[i.base];
			}
			return true;
		}
		// add r,imm8 (83 /0)
		if (!i.map && i.op == 0x83 && i.mod == 3 && (i.reg & 7) == 0 && i.rm == r && i.w && i.imm > 0 && i.imm < 0x100) {
			textAt = static_cast<uint32_t>(i.imm);
			return false;
		}
		// lea r2,[r+imm]
		if (i.Lea() && i.base == r && i.index < 0 && i.disp > 0 && i.disp < 0x100) {
			textAt = static_cast<uint32_t>(i.disp);
			return false;
		}
		return true;
	});
	return ptrAt && textAt;
}

// The routine that finds an interface item's window by its path, as
// ZScript's IExists asks it (2023: sub_1403EA710, 2027: sub_1408CBA60): the
// last call whose result IExists tests before it writes its answer into the
// command (a store to [command+0x100 or more]; 2023 branches to 1 or 0,
// 2027 uses setne: both test the lookup's result last). 0 if not found.
inline uintptr_t FromIExists()
{
	const uintptr_t fn = ZScriptHandler("IExists");
	if (!fn)
		return 0;
	// Which call's result each register holds (calls leave rbx, rsi, rdi,
	// rbp, r12-r15 as they were), and which hold the command (rcx at first).
	uintptr_t from[16] = {}, tested = 0, found = 0;
	bool cmd[16] = {};
	cmd[1] = true;
	Walk(fn, FuncEnd(fn), [&](const Insn& i) {
		int to, src;
		const bool store = i.Mem() && i.base >= 0 && i.base < 16 && cmd[i.base] && i.disp >= 0x100 &&
			((i.map == 0 && (i.op == 0x89 || i.op == 0xC7)) || (i.map == 1 && i.op == 0x11));
		if (store && tested) {
			found = tested;
			return false;
		}
		if (i.Call()) {
			from[1] = from[2] = from[8] = from[9] = from[10] = from[11] = 0;
			cmd[0] = cmd[1] = cmd[2] = cmd[8] = cmd[9] = cmd[10] = cmd[11] = false;
			from[0] = i.Target();
		} else if (RegCopy(i, to, src)) {
			from[to & 15] = from[src & 15];
			cmd[to & 15] = cmd[src & 15];
		} else if (!i.map && i.op == 0x85 && i.mod == 3 && i.w && i.reg == i.rm)
			tested = from[i.rm & 15];
		else if ((i.LoadQ() || i.Lea()) && i.reg < 16) {
			from[i.reg] = 0;
			cmd[i.reg] = false;
		}
		return true;
	});
	return found && IsFuncStart(found) ? found : 0;
}

// The view's fields, from ZScript's CanvasZoomSet (2027: sub_14088D100). It
// loads the document global, then the view (mov r,[doc+V]), then the zoom
// (mov e,[view+Z]), and calls the zoom setter (2027: sub_14202ABB0). The
// setter reads the document rectangle's corners as cvttss2si [v+R+8] then
// [v+R]: Jef's size is that +R+8 (x1, y1). It stores the zoom
// (mov [v+Z],e) and then calls the view's layout (2027: sub_14202A740),
// which stores the document's origin in the view as two floats (+P), and
// then loads them as one qword (mov r,[v+P]) to add the windows' positions
// and store the origin in the window image (+O, +O+4). 2025-2027: V 0x320,
// R+8 0x150, P 0x160, Z 0x168, O 0x16C.
struct ViewFields { uint32_t docView = 0, size = 0, docPos = 0, zoom = 0, origin = 0; };
inline bool ViewFieldsByZoomSet(uintptr_t doc, ViewFields& v)
{
	v = {};
	const uintptr_t fn = doc ? ZScriptHandler("CanvasZoomSet") : 0;
	if (!fn)
		return false;
	int rd = -1, rv = -1;
	uintptr_t setter = 0;
	Walk(fn, FuncEnd(fn), [&](const Insn& i) {
		if (rd < 0) {
			if (i.LoadQ() && i.base == 16 && i.Rip() == doc) rd = i.reg;
		} else if (rv < 0) {
			if (i.LoadQ() && i.base == rd && i.index < 0 && i.disp > 0) {
				rv = i.reg;
				v.docView = static_cast<uint32_t>(i.disp);
			}
		} else if (!v.zoom) {
			if ((i.LoadD() || i.LoadSS()) && i.base == rv && i.index < 0 && i.disp > 0) v.zoom = static_cast<uint32_t>(i.disp);
		} else if (i.Call()) {
			setter = i.Target();
			return false;
		}
		return true;
	});
	if (!setter || !IsFuncStart(setter))
		return false;
	int cvtBase = -1;
	int32_t cvtAt = 0;
	bool stored = false;
	uintptr_t layout = 0;
	Walk(setter, FuncEnd(setter), [&](const Insn& i) {
		if (i.map == 1 && i.op == 0x2C && i.pfx == 2 && i.Mem() && i.base >= 0 && i.base < 16 && i.index < 0) {
			if (!v.size && i.base == cvtBase && i.disp == cvtAt - 8 && cvtAt > 8) v.size = static_cast<uint32_t>(cvtAt);
			cvtBase = i.base;
			cvtAt = i.disp;
		}
		if (i.StoreD() && i.index < 0 && i.disp == static_cast<int32_t>(v.zoom))
			stored = true;
		else if (stored && i.Call()) {
			layout = i.Target();
			return false;
		}
		return true;
	});
	if (!v.size || !layout || !IsFuncStart(layout))
		return false;
	int b = -1, since = 99;
	int32_t loaded = -1, first = -1;
	std::vector<int32_t> stores;
	Walk(layout, FuncEnd(layout), [&](const Insn& i) {
		++since;
		if (b < 0) {
			if (i.LoadD() && i.base >= 0 && i.base < 16 && i.index < 0 && i.disp == static_cast<int32_t>(v.zoom)) b = i.base;
			return true;
		}
		if (i.StoreSS() && i.base == b && i.index < 0) {
			if (loaded >= 0 && since <= 8) {
				if (first < 0)
					first = i.disp;
				else if (i.disp == first + 4) {
					v.docPos = static_cast<uint32_t>(loaded);
					v.origin = static_cast<uint32_t>(first);
					return false;
				}
			}
			stores.push_back(i.disp);
		}
		if (i.LoadQ() && i.base == b && i.index < 0) {
			loaded = i.disp;
			since = 0;
			first = -1;
		}
		return true;
	});
	// The origin in the view is this routine's own result: stored before.
	const bool computed = std::find(stores.begin(), stores.end(), static_cast<int32_t>(v.docPos)) != stores.end() &&
		std::find(stores.begin(), stores.end(), static_cast<int32_t>(v.docPos) + 4) != stores.end();
	return v.docView && v.zoom && v.docPos && v.origin && computed;
}

// An interface item's hotkey word: what ZBrush passes as the key (r8w) to
// the routine that adds a key to its hotkey table, read from the item's
// record (mov r,[window+oItemRecord]; movzx r8d,word [r+K]; call add). The
// table is the one the hotkey owner searches: the add routine multiplies by
// the same record size (imul r,r,104h in 2025-2027). One such place in
// 2025-2027, each K 0x84; places that disagree: 0.
inline uint32_t ItemKeyByStore()
{
	const State& s = S();
	if (!s.hotkeyOwnerFn || !s.oItemRecord)
		return 0;
	uintptr_t lookup = 0;
	int64_t stride = 0;
	Walk(s.hotkeyOwnerFn, s.hotkeyOwnerFn + 0x40, [&](const Insn& i) {
		if (i.Call()) {
			lookup = i.Target();
			return false;
		}
		return !i.Ret();
	});
	if (!lookup || !IsFuncStart(lookup))
		return 0;
	Walk(lookup, lookup + 0x80, [&](const Insn& i) {
		if (!i.map && i.op == 0x69 && i.imm >= 0x40 && i.imm < 0x1000) {
			stride = i.imm;
			return false;
		}
		return !i.Ret();
	});
	if (!stride)
		return 0;
	auto addsToTable = [&](uintptr_t f) {
		bool hit = false;
		if (f != lookup && IsFuncStart(f))
			Walk(f, f + 0x80, [&](const Insn& i) {
				if (!i.map && i.op == 0x69 && i.imm == stride) {
					hit = true;
					return false;
				}
				return !i.Ret();
			});
		return hit;
	};
	uint32_t found = 0;
	bool clash = false;
	for (uintptr_t a = s.codeLo; a + 16 < s.codeHi; ++a) {
		const unsigned char* q = static_cast<const unsigned char*>(memchr(reinterpret_cast<const void*>(a), 0x8B, s.codeHi - 16 - a));
		if (!q)
			break;
		a = reinterpret_cast<uintptr_t>(q);
		if (a == s.codeLo || (q[-1] & 0xF8) != 0x48)
			continue;
		const Insn f = Decode(a - 1);
		if (!f.LoadQ() || f.index >= 0 || f.disp != static_cast<int32_t>(s.oItemRecord))
			continue;
		int n = 0, k = -1;
		Walk(f.Next(), f.Next() + 0x40, [&](const Insn& i) {
			if (++n > 6)
				return false;
			if (i.map == 1 && i.op == 0xB7 && i.Mem() && i.base == f.reg && i.index < 0 && i.reg == 8 && i.disp > 0)
				k = i.disp;
			if (i.Call()) {
				if (k > 0 && addsToTable(i.Target())) {
					clash = clash || (found && found != static_cast<uint32_t>(k));
					found = static_cast<uint32_t>(k);
				}
				return false;
			}
			return !i.Ret();
		});
	}
	return clash ? 0 : found;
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
	// Where texts may be (FindText): each section's file contents (all of a
	// section with none: a packer fills it at run time, as 2023's), less the
	// code.
	s.dataRanges.clear();
	const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
	for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
		const DWORD len = sec[i].SizeOfRawData ? std::min(sec[i].SizeOfRawData, sec[i].Misc.VirtualSize) : sec[i].Misc.VirtualSize;
		const uintptr_t a = s.lo + sec[i].VirtualAddress, b = a + len;
		if (a < s.codeLo)
			s.dataRanges.push_back({a, std::min(b, s.codeLo)});
		if (b > s.codeHi)
			s.dataRanges.push_back({std::max(a, s.codeHi), b});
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
	// Read directly where the caller asked (DirectReads): ZBrush's own thread
	// inside a blit, where nothing it reads can be freed meanwhile and a
	// fault is caught (SafeCompose). Each ReadProcessMemory is a system call:
	// a blit's few hundred cost about 1 ms (build 393's timing).
	if (tDirectReads) {
		if (!at)
			return false;
		memcpy(&out, reinterpret_cast<const void*>(at), sizeof(T));
		return true;
	}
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
	const State& s = S();
	if (!obj || !s.oImgSize || !Get(obj + s.oImgSize, w) || !Get(obj + s.oImgSize + 4, h) || !Get(obj + s.oImgHolder, handle) ||
		!Get(obj + s.oImgBpp, bpp) || !Get(obj + s.oImgStride, stride))
		return false;
	if (!(w >= 1 && w < 65536 && h >= 1 && h < 65536) || (bpp != 32) || stride < static_cast<int>(w) * 4 || !handle || !Get(handle + s.oImgPixels, px) || !px)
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
	return d && Get(d + S().oDocComposite, i) && ImageOf(i, out);
}

// The composite's planes: 272 depth, 280 shaded colour.
inline bool Plane(int off, Img& out)
{
	uintptr_t d = Doc(), i = 0, p = 0;
	return d && Get(d + S().oDocComposite, i) && i && Get(i + off, p) && ImageOf(p, out);
}
inline bool Depth(Img& out) { return Plane(272, out); }
inline bool Shaded(Img& out) { return Plane(280, out); }

// The current layer's depth plane: ZBrush draws a frame into the composite's
// part by part and copies a finished one into this (D+oLayers + 16 x current
// layer, current at D+oLayerCur, count just before it; 2023: 232, 496, 492;
// 2027: 240, 504, 500). The two alike is a finished frame.
inline bool LayerDepth(Img& out)
{
	const State& s = S();
	uintptr_t d = Doc(), layer = 0, p = 0;
	int count = 0, cur = 0;
	if (!d || !s.oLayers || !s.oLayerCur || !Get(d + s.oLayerCur - 4, count) || !Get(d + s.oLayerCur, cur) || count < 1 || count > 256 || cur < 0 || cur >= count)
		return false;
	return Get(d + s.oLayers + 16 * static_cast<uintptr_t>(cur), layer) && layer && Get(layer + 272, p) && ImageOf(p, out);
}

// What EmptyIn falls back on: 2023's D+1064 holds about this in every project
// tried (where the border reads 24000 as well as 35840), so the value itself,
// not that field (whose place differs by version), is used.
inline float EmptyDepth() { return 35839.0f; }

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
	if (!d || !S().oDocView || !S().oViewRect || !Get(d + S().oDocView, vw) || !vw)
		return false;
	float rect[4], size[2], zoom, org[2];
	const State& s = S();
	if (!s.oViewSize || !Get(vw + s.oViewRect, rect) || !Get(vw + s.oViewSize, size) || !Get(vw + s.oViewDocPos, f) ||
		!Get(vw + s.oViewZoom, zoom) || !Get(vw + s.oViewOrigin, org))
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

// ZBrush's Thumbnail View, in window-image pixels, as its routine (2023:
// sub_1414A2780) places it for drawing (magnified): shown when the Show
// switch (interface item at thumbShowAt, bit 0 of +28) is on and the mode
// float at [[thumbOff]+0x38]+0x70 is 0; Size (thumbSizeAt, value at +32)
// times Magnify (thumbMagAt) on the document's longer side, the other by its
// aspect; at the view's inner rectangle's top left, 33 in when the switch at
// thumbInsetAt is on, then 1 across and down. False when it is not shown or
// not found.
inline bool Thumbnail(const ViewMap& v, int& x0, int& y0, int& x1, int& y1)
{
	const State& s = S();
	uintptr_t ui = 0, show = 0, size = 0, inset = 0, t = 0, d = Doc();
	unsigned char bits = 0;
	float sz = 0, off = 1, dw = 0, dh = 0;
	if (!s.uiGlobal || !s.thumbOffGlobal || !s.thumbShowAt || !d || !Get(s.uiGlobal, ui) || !ui || !Get(ui + s.thumbShowAt, show) || !show ||
		!Get(show + 28, bits) || !(bits & 1) || !Get(ui + s.thumbSizeAt, size) || !size || !Get(size + 32, sz) || sz < 1 ||
		!Get(s.thumbOffGlobal, t) || !t || !Get(t + 0x38, t) || !t || !Get(t + 0x70, off) || off != 0 ||
		!Get(d + 64, dw) || !Get(d + 68, dh) || dw < 1 || dh < 1)
		return false;
	int in = 0;
	if (Get(ui + s.thumbInsetAt, inset) && inset && Get(inset + 28, bits) && (bits & 1))
		in = 33;
	uintptr_t mag = 0;
	float mg = 1;
	if (!Get(ui + s.thumbMagAt, mag) || !mag || !Get(mag + 32, mg) || mg < 1 || mg > 100)
		mg = 1;
	const int n = static_cast<int>(sz) * static_cast<int>(mg), iw = static_cast<int>(dw), ih = static_cast<int>(dh);
	const double w = iw < ih ? static_cast<double>(n) / ih * iw : n, h = iw < ih ? n : static_cast<double>(n) / iw * ih;
	x0 = v.vx0 + in + 1;
	y0 = v.vy0 + in + 1;
	x1 = x0 + static_cast<int>(ceil(w));
	y1 = y0 + static_cast<int>(ceil(h));
	return true;
}

// ZBrush's Lightbox panel, in window-image pixels, while it shows. The
// Lightbox (thumbOffGlobal, sub_140571B10's allocation) holds at +0x38 the
// container of its panels (sub_14054F8E0): +0x70 how far it has faded in (0
// hidden, 1 shown), +56 bits 1 and 2 while it fades in or out, +76 how many
// panels, their pointers from +80; each panel's rectangle (x0, y0, x1, y1,
// floats) at +60, as sub_140547C30 draws it (it slides in from above the
// canvas). The panels' union; false when none shows or it is not found.
// Checked in 2027.1.0.1's code (the same offsets, nothing to change): the
// container's constructor (sub_140A41AB0: count +4Ch = 0, panel stored at
// [this+count*8+50h]) and its draw (sub_140A52660: bits 1/2 at +38h fading
// +70h in/out, loop over +4Ch panels from +50h, each given the rectangle at
// +3Ch..+48h); the panel's draw (sub_140A4CF80) writes its own +3Ch..+48h
// and makes its image from their width and height, as 2023's does. The
// panel class grew in 2027 (0x29250 to 0x29320 bytes, a field +74h to +80h),
// but not before +4Ch.
inline bool Lightbox(int& x0, int& y0, int& x1, int& y1)
{
	const State& s = S();
	uintptr_t lb = 0, c = 0;
	float fade = 0;
	uint32_t bits = 0;
	int n = 0;
	if (!s.thumbOffGlobal || !Get(s.thumbOffGlobal, lb) || !lb || !Get(lb + 0x38, c) || !c || !Get(c + 0x70, fade) || !Get(c + 56, bits) ||
		!Get(c + 76, n) || n < 1 || n > 16 || (fade <= 0 && !(bits & 3)))
		return false;
	double a0 = 1e9, b0 = 1e9, a1 = -1e9, b1 = -1e9;
	for (int i = 0; i < n; ++i) {
		uintptr_t p = 0;
		float r[4];
		if (!Get(c + 80 + 8 * i, p) || !p || !Get(p + 60, r[0]) || !Get(p + 64, r[1]) || !Get(p + 68, r[2]) || !Get(p + 72, r[3]))
			return false;
		if (!(r[2] > r[0] && r[3] > r[1] && fabs(r[0]) < 1e5 && fabs(r[1]) < 1e5 && fabs(r[2]) < 1e5 && fabs(r[3]) < 1e5))
			continue;
		a0 = std::min<double>(a0, r[0]);
		b0 = std::min<double>(b0, r[1]);
		a1 = std::max<double>(a1, r[2]);
		b1 = std::max<double>(b1, r[3]);
	}
	if (a1 <= a0 || b1 <= b0)
		return false;
	x0 = static_cast<int>(floor(a0));
	y0 = static_cast<int>(floor(b0));
	x1 = static_cast<int>(ceil(a1));
	y1 = static_cast<int>(ceil(b1));
	return true;
}

// The thumbnail's own image and the part of it ZBrush copies into the
// Thumbnail View's rectangle (its rect at +72: x0, y0, x1, y1). 2023 keeps
// the image in a global, 2027 in the canvas view (thumbImgInView).
inline bool ThumbnailImage(Img& img, float src[4])
{
	const State& s = S();
	uintptr_t o = 0, view = 0;
	const uintptr_t d = Doc();
	const bool got = s.thumbImgGlobal ? Get(s.thumbImgGlobal, o)
		: s.thumbImgInView && d && s.oDocView && Get(d + s.oDocView, view) && view && Get(view + s.thumbImgInView, o);
	return got && o && ImageOf(o, img) && Get(o + s.oImgRect, src[0]) && Get(o + s.oImgRect + 4, src[1]) &&
		Get(o + s.oImgRect + 8, src[2]) && Get(o + s.oImgRect + 12, src[3]) && src[2] > src[0] && src[3] > src[1];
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

// Prefer the discovered image layout. Keep the historical layout, needed
// by older hosts, only if the window and both canvas planes independently
// agree with the live document geometry.
inline bool CanvasReads()
{
	State& s = S();
	Img w, depth, shaded;
	ViewMap v;
	auto reads = [&](bool historical) {
		return Doc() && Window(w) && View(v) && (!historical ||
			(Depth(depth) && Shaded(shaded) && depth.w == shaded.w && depth.h == shaded.h &&
				fabs(depth.w - v.docW) <= 0.5 && fabs(depth.h - v.docH) <= 0.5));
	};
	if (reads(!s.imageLayoutFound))
		return true;
	const uint32_t known[] = {0x40, 0x48, 0x90, 0x40, 0xA0, 0xA4, 0x90};
	uint32_t* const found[] = {&s.oImgSize, &s.oImgRect, &s.oImgHolder, &s.oImgPixels, &s.oImgBpp, &s.oImgStride, &s.oViewRect};
	uint32_t was[7];
	bool differs = false;
	for (int k = 0; k < 7; ++k) {
		was[k] = *found[k];
		differs = differs || was[k] != known[k];
		*found[k] = known[k];
	}
	if (differs && reads(true)) {
		s.imageLayoutFound = false;
		s.notes += " image or view fields: those read from the code don't read, 2023-2027's do (used);";
		return true;
	}
	for (int k = 0; k < 7; ++k)
		*found[k] = was[k];
	return false;
}

// Locates everything; true when all of it was found and reads sanely. exe is
// ZBrush's image (another one, mapped by test\NativeScan.cpp, to check a
// ZBrush version without running it: only the reads at the end then fail).
inline std::mutex& ResolveLock()
{
	static std::mutex m;
	return m;
}

// Only the menu bar and the routine that lays it out, by their meaning, on
// ZBrush's thread inside Jef's script (RSMenuBar): ZBrush redraws its
// interface when the script ends, so the JEF menu shows in its place at
// once. Laid out from a timer after the script (builds 350-353), the bar
// kept showing JEF at the end until something redrew it. Resolve, on a
// thread of its own, finds the rest (and these again). True if both found.
inline bool ResolveMenuBar(HMODULE exe = GetModuleHandleW(nullptr))
{
	std::lock_guard<std::mutex> hold(ResolveLock());
	State& s = S();
	if (s.tried || (s.menuBarGlobal && s.layoutFn))
		return s.menuBarGlobal && s.layoutFn;
	ReadImage(exe);
	struct FreeIndex {
		~FreeIndex() { CodeIndexFree(); }
	} freeIndex;
	// IPalette's item path is where a command keeps it, as IPress reads it.
	uint32_t ptrAt = 0, textAt = 0;
	if (CommandPath(ZScriptHandler("IPress"), ptrAt, textAt)) {
		s.cmdPtrAt = ptrAt;
		s.cmdTextAt = textAt;
	}
	s.menuBarGlobal = MenuBarByIPalette();
	s.layoutFn = LayoutByIHide();
	return s.menuBarGlobal && s.layoutFn;
}

inline bool Resolve(HMODULE exe = GetModuleHandleW(nullptr))
{
	// Jef runs it on a thread of its own as ZBrush starts (RSMenuBar): a
	// call from elsewhere meanwhile waits for it, then has its result.
	std::lock_guard<std::mutex> hold(ResolveLock());
	State& s = S();
	if (s.tried) {
		// Found, but not yet readable (the menu bar's call comes as ZBrush
		// starts, maybe before its document is set up): checked again.
		if (!s.ok && s.docGlobal && s.winGlobal && s.projGlobal && s.oDocView && s.oCamPos && s.oCamScale && s.oDocComposite) {
			s.ok = true;
			s.ok = CanvasReads();
		}
		return s.ok;
	}
	s.tried = true;
	ReadImage(exe);
	// The code index lives only while Resolve does (tens of megabytes).
	struct FreeIndex {
		~FreeIndex() { CodeIndexFree(); }
	} freeIndex;
	// Each pattern counts only where what it means checks out: a global it
	// loads lies in ZBrush's data, a function starts where ZBrush's function
	// table says one does. A pattern whose matches disagree, or with none
	// that checks out, is not used (see FindOne).
	auto data = [](uintptr_t g) { return IsData(g) ? g : 0; };
	// TransformGet's handler: lea r14,[..]; mov rax,[g_ZDocument]; xorps xmm0,xmm0
	uintptr_t a = FindOne("document", "4C 8D 35 ? ? ? ? 48 8B 05 ? ? ? ? 0F 57 C0", [&](uintptr_t t) { return data(RipTarget(t + 7, 3, 7)); });
	// mov rcx,[g_WindowImage]; mov rdx,rdi; call ..; add rdi,10h
	uintptr_t b = FindOne("window image", "48 8B 0D ? ? ? ? 48 8B D7 E8 ? ? ? ? 48 83 C7 10", [&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	// lea rdx,[g_ProjRecord]; mov r8d,168h; (copied out in three places)
	uintptr_t c = FindOne("projection", "48 8D 15 ? ? ? ? 41 B8 68 01 00 00 89 05 ? ? ? ? 48 8D 0D ? ? ? ? E8",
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
	if (const uintptr_t l = LayoutByIHide()) {
		if (s.layoutFn && s.layoutFn != l)
			s.notes += " menu bar layout: IHide's differs from the pattern's;";
		s.layoutFn = s.layoutFn ? s.layoutFn : l;
	}
	WindowLinksByLayout(s);
	if (!s.oFirstChild || !s.oNextSibling) s.notes += " window links: not found in native layout;";
	// The Thumbnail View's rectangle (sub_1414A2780): mov rcx,[interface
	// items]; mov rax,[rcx+8400h]; test rax,rax, and mov rax,[..]; xorps
	// xmm1,xmm1; mov rcx,[rax+38h]; mov eax,[rcx+70h]. Optional.
	s.uiGlobal = FindOne("interface items", "48 8B 0D ? ? ? ? 48 8B 81 00 84 00 00 48 85 C0", [&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	s.thumbOffGlobal = FindOne("thumbnail mode", "48 8B 05 ? ? ? ? 0F 57 C9 48 8B 48 38 8B 41 70", [&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	if (const uintptr_t lb = LightboxByInit()) {
		if (s.thumbOffGlobal && s.thumbOffGlobal != lb)
			s.notes += " Lightbox: its start-up's differs from the pattern's;";
		s.thumbOffGlobal = s.thumbOffGlobal ? s.thumbOffGlobal : lb;
	}
	// The thumbnail's image, which ZBrush copies into its rectangle
	// (sub_1414A25C0: mov qword [image],0; mov r9b,1). Optional.
	s.thumbImgGlobal = FindOne("thumbnail image", "48 C7 05 ? ? ? ? 00 00 00 00 41 B1 01", [&](uintptr_t t) { return data(RipTarget(t, 3, 11)); });
	// The idle check (sub_140A606E0) after its timeout: mov rax,[rcx+0B840h];
	// test rax,rax; jz; movzx eax,byte [rax+1Ch]; and al,1; jz; call
	// screensaver; call clock; mov [..],eax; mov byte [idle busy],0. Optional.
	s.idleBusyGlobal = FindOne("screensaver", "48 8B 81 40 B8 00 00 48 85 C0 74 ? 0F B6 40 1C 24 01 74 ? E8 ? ? ? ? E8 ? ? ? ? 89 05 ? ? ? ? C6 05 ? ? ? ? 00",
		[&](uintptr_t t) { return IsFuncStart(RipTarget(t + 20, 1, 5)) ? data(RipTarget(t + 36, 2, 7)) : 0; });
	{
		uintptr_t busy = 0, ui = 0;
		if (ScreensaverByUse(busy, ui)) {
			if ((s.idleBusyGlobal && s.idleBusyGlobal != busy) || (s.uiGlobal && ui && s.uiGlobal != ui))
				s.notes += " screensaver: by its use differs from the patterns';";
			// The pattern missed (2022) but its use found it: say so instead.
			const size_t miss = s.idleBusyGlobal ? std::string::npos : s.notes.find(" screensaver: not found;");
			if (miss != std::string::npos)
				s.notes.replace(miss, 24, " screensaver: found by its use;");
			s.idleBusyGlobal = s.idleBusyGlobal ? s.idleBusyGlobal : busy;
			s.uiGlobal = s.uiGlobal ? s.uiGlobal : ui;
		}
	}
	// IPress: where ZScript's commands are registered (sub_1403BC830 ...): lea
	// rcx,[name]; call register; mov r8d,..; lea rcx,[help]; mov rbx,rax; lea
	// rdx,[rax+2243h]; mov dword [rax+2710h],0; call; lea rax,[handler]; mov
	// r8d,0FFh; mov [rbx+2648h],rax. Counts only where the name is "IPress"
	// and the handler starts a function; the lookup is the call after its
	// mov rcx,[r14+0B0h]; add rcx,1Ch (the command's item path). Optional.
	s.ipressFn = FindOne("IPress",
		"48 8D 0D ? ? ? ? E8 ? ? ? ? 41 B8 ? ? ? ? 48 8D 0D ? ? ? ? 48 8B D8 48 8D 90 43 22 00 00 C7 80 10 27 00 00 00 00 00 00 E8 ? ? ? ? 48 8D 05 ? ? ? ? 41 B8 FF 00 00 00 48 89 83 48 26 00 00",
		[&](uintptr_t t) -> uintptr_t {
			const uintptr_t name = RipTarget(t, 3, 7), fn = RipTarget(t + 50, 3, 7);
			// The name is text in ZBrush's image (not 8-aligned, as a global is).
			return name >= s.lo && name < s.hi && (name < s.codeLo || name >= s.codeHi) && Readable(reinterpret_cast<void*>(name), 7) && memcmp(reinterpret_cast<const void*>(name), "IPress", 7) == 0 &&
				IsFuncStart(fn) ? fn : 0;
		});
	// Not by that pattern (2027 is built otherwise): by its ZScript name.
	if (!s.ipressFn)
		s.ipressFn = ZScriptHandler("IPress");
	if (s.ipressFn) {
		static const unsigned char kLook[] = {0x49, 0x8B, 0x8E, 0xB0, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC1, 0x1C, 0xE8};
		for (uintptr_t a = s.ipressFn; a < s.ipressFn + 0x100 && !s.findItemFn; ++a)
			if (memcmp(reinterpret_cast<const void*>(a), kLook, sizeof kLook) == 0 && IsFuncStart(RipTarget(a + 11, 1, 5)))
				s.findItemFn = RipTarget(a + 11, 1, 5);
		// 2027's IPress looks its item up through a string object; IExists
		// still asks the lookup by the path's text.
		if (!s.findItemFn)
			s.findItemFn = FromIExists();
		if (!CommandPath(s.ipressFn, s.cmdPtrAt, s.cmdTextAt)) {
			s.ipressFn = 0;
			s.notes += " IPress: how it reads its command not recognised;";
		}
		if (!s.findItemFn) {
			s.ipressFn = 0;
			s.notes += " IPress: its item lookup not found;";
		}
	}
	// The tooltip window: mov [tooltip],rbx; mov [rax+98h],rbx; mov rdx,[..];
	// mov rcx,[tooltip]; call (sub_1414D9F00 puts it in its parent). The
	// same global both times. Optional.
	s.tooltipGlobal = FindOne("tooltip", "48 89 1D ? ? ? ? 48 89 98 98 00 00 00 48 8B 15 ? ? ? ? 48 8B 0D ? ? ? ? E8", [&](uintptr_t t) {
		const uintptr_t g = RipTarget(t, 3, 7);
		return g == RipTarget(t + 21, 3, 7) ? data(g) : 0;
	});
	if (const uintptr_t t = TooltipByInit()) {
		if (s.tooltipGlobal && s.tooltipGlobal != t)
			s.notes += " tooltip: its set-up's differs from the pattern's;";
		s.tooltipGlobal = s.tooltipGlobal ? s.tooltipGlobal : t;
	}
	// Closing the popup, as ZBrush does in many places: mov rcx,[menu
	// manager]; call open?; test al,al; jz; mov rcx,[menu manager]; call
	// close. The same global both times, close starts a function, and
	// open? is mov rax,[popup host]; test rax,rax; jz; xorps xmm0,xmm0;
	// ucomiss xmm0,[rax+0E0h] (the host's shown amount). Optional.
	s.popupCloseFn = FindOne("popup close", "48 8B 0D ? ? ? ? E8 ? ? ? ? 84 C0 74 ? 48 8B 0D ? ? ? ? E8", [&](uintptr_t t) -> uintptr_t {
		const uintptr_t g = RipTarget(t, 3, 7), open = RipTarget(t + 7, 1, 5), close = RipTarget(t + 23, 1, 5);
		if (g != RipTarget(t + 16, 3, 7) || !PopupPairOk(g, open, close))
			return 0;
		s.popupMgrGlobal = g;
		s.popupOpenFn = open;
		return close;
	});
	if (!s.popupCloseFn)
		s.popupMgrGlobal = s.popupOpenFn = 0;
	{
		uintptr_t g = 0, o = 0, c = 0;
		if (PopupsByUse(g, o, c)) {
			if (s.popupCloseFn && (s.popupCloseFn != c || s.popupMgrGlobal != g || s.popupOpenFn != o))
				s.notes += " popup close: by its use differs from the pattern's;";
			if (!s.popupCloseFn) {
				s.popupMgrGlobal = g;
				s.popupOpenFn = o;
				s.popupCloseFn = c;
			}
		}
	}
	// Who has a key, as ZBrush asks when you assign one (sub_1405426E0, "key
	// already used"): mov rcx,[your hotkeys]; mov edx,ebx; call owner; test
	// rax,rax; jnz; mov rcx,[standard hotkeys]; mov edx,ebx; call owner; xor
	// dil,dil. Two globals, the same routine, which starts a function. Optional.
	s.hotkeyOwnerFn = FindOne("hotkey owner", "48 8B 0D ? ? ? ? 8B D3 E8 ? ? ? ? 48 85 C0 75 ? 48 8B 0D ? ? ? ? 8B D3 E8 ? ? ? ? 40 32 FF", [&](uintptr_t t) -> uintptr_t {
		const uintptr_t user = RipTarget(t, 3, 7), standard = RipTarget(t + 19, 3, 7), fn = RipTarget(t + 9, 1, 5);
		if (!data(user) || !data(standard) || user == standard || fn != RipTarget(t + 28, 1, 5) || !IsFuncStart(fn))
			return 0;
		s.hotkeyUserGlobal = user;
		s.hotkeyStdGlobal = standard;
		return fn;
	});
	if (!s.hotkeyOwnerFn)
		s.hotkeyUserGlobal = s.hotkeyStdGlobal = 0;
	{
		uintptr_t u = 0, st = 0, o = 0;
		if (HotkeyOwnerByUse(u, st, o)) {
			if (s.hotkeyOwnerFn && (s.hotkeyOwnerFn != o || s.hotkeyUserGlobal != u || s.hotkeyStdGlobal != st))
				s.notes += " hotkey owner: by its use differs from the pattern's;";
			if (!s.hotkeyOwnerFn) {
				s.hotkeyOwnerFn = o;
				s.hotkeyUserGlobal = u;
				s.hotkeyStdGlobal = st;
			}
		}
	}
	// An item's path, as the same routine gets it (twice): mov r9b,1; mov
	// [rsp+20h],rsi (0); mov rdx,rbp (the window); call path. Optional.
	s.itemPathFn = FindOne("item path", "41 B1 01 48 89 74 24 20 48 8B D5 E8", [&](uintptr_t t) -> uintptr_t {
		const uintptr_t fn = RipTarget(t + 11, 1, 5);
		return IsFuncStart(fn) ? fn : 0;
	});
	// The menu bar by IPalette (needs the command layout read from IPress).
	if (const uintptr_t mb = MenuBarByIPalette()) {
		if (s.menuBarGlobal && s.menuBarGlobal != mb)
			s.notes += " menu bar: IPalette's differs from the pattern's;";
		s.menuBarGlobal = s.menuBarGlobal ? s.menuBarGlobal : mb;
	}
	if (s.hotkeyOwnerFn)
		if (const uintptr_t ip = ItemPathByUse(s.hotkeyOwnerFn)) {
			if (s.itemPathFn && s.itemPathFn != ip)
				s.notes += " item path: by its use differs from the pattern's;";
			s.itemPathFn = s.itemPathFn ? s.itemPathFn : ip;
		}
	// IUnPress, registered as IPress is but without its mov dword
	// [rax+2710h],0: lea rcx,[name]; call register; ...; lea rax,[handler].
	// Counts only where the name is "IUnPress" and the handler starts a
	// function. Optional.
	s.iunpressFn = FindOne("IUnPress",
		"48 8D 0D ? ? ? ? E8 ? ? ? ? 41 B8 ? ? ? ? 48 8D 0D ? ? ? ? 48 8B D8 48 8D 90 43 22 00 00 E8 ? ? ? ? 48 8D 05 ? ? ? ? 41 B8 FF 00 00 00 48 89 83 48 26 00 00",
		[&](uintptr_t t) -> uintptr_t {
			const uintptr_t name = RipTarget(t, 3, 7), fn = RipTarget(t + 40, 3, 7);
			return name >= s.lo && name < s.hi && (name < s.codeLo || name >= s.codeHi) && Readable(reinterpret_cast<void*>(name), 9) &&
				memcmp(reinterpret_cast<const void*>(name), "IUnPress", 9) == 0 && IsFuncStart(fn) ? fn : 0;
		});
	if (!s.iunpressFn)
		s.iunpressFn = ZScriptHandler("IUnPress");
	// It must read its command as IPress does (Jef builds one command for both).
	if (s.iunpressFn) {
		uint32_t p = 0, t = 0;
		if (!s.ipressFn || !CommandPath(s.iunpressFn, p, t) || p != s.cmdPtrAt || t != s.cmdTextAt) {
			s.iunpressFn = 0;
			s.notes += " IUnPress: reads its command unlike IPress;";
		}
	}
	if (s.ipressFn) {
		ScriptPointerLayout pointer;
		const uintptr_t script = ScriptPointerByPress(s.ipressFn, s.findItemFn, pointer);
		const uintptr_t event = script ? PointerEventByRestore(pointer, s.pointerMoveEvent) : 0;
		if (event) {
			s.scriptPointerFn = script;
			s.pointerGlobal = pointer.global;
			s.oPointerPosition = pointer.position;
			s.oPointerCapture = PointerCaptureByEvent(event, pointer.position);
			s.pointerEventFn = event;
		} else {
			s.notes += script ? " mode shortcut hover: mouse event not found;" : " mode shortcut hover: script pointer not found;";
		}
	}
	// IEnable and IDisable, by their ZScript names; each must read its command
	// as IPress does (Jef builds one command for all of them).
	{
		const char* const names[2] = {"IEnable", "IDisable"};
		uintptr_t* const fns[2] = {&s.ienableFn, &s.idisableFn};
		for (int k = 0; k < 2; ++k) {
			*fns[k] = s.ipressFn ? ZScriptHandler(names[k]) : 0;
			uint32_t p = 0, t = 0;
			if (*fns[k] && (!CommandPath(*fns[k], p, t) || p != s.cmdPtrAt || t != s.cmdTextAt)) {
				*fns[k] = 0;
				s.notes += std::string(" ") + names[k] + ": reads its command unlike IPress;";
			}
		}
	}
	// A key let go (case 50012h): mov rsi,[assigning]; movzx edi,cx; mov
	// [key],cx. Optional.
	s.keyAssignGlobal = FindOne("hotkey assigning", "48 8B 35 ? ? ? ? 0F B7 F9 66 89 0D", [&](uintptr_t t) { return data(RipTarget(t, 3, 7)); });
	// mov edx,50001h; mov rcx,rbx; call; cmp [text box],r13. Optional.
	s.keyFocusGlobal = FindOne("text box", "BA 01 00 05 00 48 8B CB E8 ? ? ? ? 4C 39 2D", [&](uintptr_t t) { return data(RipTarget(t + 13, 3, 7)); });
	{
		uintptr_t tb = 0, as = 0;
		if (KeyHandlerGlobals(tb, as)) {
			if ((s.keyFocusGlobal && s.keyFocusGlobal != tb) || (s.keyAssignGlobal && s.keyAssignGlobal != as))
				s.notes += " key handling: its globals differ from the patterns';";
			s.keyFocusGlobal = s.keyFocusGlobal ? s.keyFocusGlobal : tb;
			s.keyAssignGlobal = s.keyAssignGlobal ? s.keyAssignGlobal : as;
		}
	}
	// mov rax,[popup]; test; jz; mov rcx,[rax+70h]; ..; mov rcx,[rcx+78h]; ..;
	// call [type]; movzx edi,[key]; cmp eax,3Ah ...; then call wants, 42h on.
	s.keyPopupWantsFn = FindOne("popup keys", "48 8B 05 ? ? ? ? 48 85 C0 74 ? 48 8B 48 70 48 85 C9 74 ? 48 8B 49 78 48 85 C9 74 ? 48 8B 01 FF 50 08 0F B7 3D",
		[&](uintptr_t t) -> uintptr_t {
			const uintptr_t g = RipTarget(t, 3, 7);
			if (!data(g) || !Readable(reinterpret_cast<void*>(t + 0x42), 5) || *reinterpret_cast<const uint8_t*>(t + 0x42) != 0xE8)
				return 0;
			// wants is a leaf (no entry in ZBrush's function table, as build
			// 335 asked): its first test checked instead, cmp dword
			// [rcx+120h],0 (the popup's +288).
			static const unsigned char kWants[] = {0x83, 0xB9, 0x20, 0x01, 0x00, 0x00, 0x00};
			const uintptr_t fn = RipTarget(t + 0x42, 1, 5);
			if (fn < s.codeLo || fn >= s.codeHi || !Readable(reinterpret_cast<void*>(fn), sizeof kWants) ||
				memcmp(reinterpret_cast<const void*>(fn), kWants, sizeof kWants) != 0 || (s.keyPopupGlobal && s.keyPopupGlobal != g))
				return 0;
			s.keyPopupGlobal = g;
			return fn;
		});
	if (!s.keyPopupWantsFn)
		s.keyPopupGlobal = 0;
	// Fields every version so far shares (2023.1.1, 2025.2, 2027.1), each read
	// from the code that uses it. Where that code isn't recognised, the shared
	// value is kept and a note says so (the Compatibility Check then shows
	// whether its reads still make sense).
	auto pick = [&](uint32_t& field, uint32_t found, uint32_t known, const char* name) {
		field = found ? found : known;
		if (!found)
			s.notes += std::string(" ") + name + ": not found in the code, 2023-2027's used;";
		else if (found != known)
			s.notes += std::string(" ") + name + ": differs from 2023-2027's;";
	};
	{
		uintptr_t tb = 0, as = 0, h = 0;
		KeyHandlerGlobals(tb, as, &h);
		PopupKeys pk;
		const bool pf = PopupKeysByUse(h, pk);
		if (pf && s.keyPopupWantsFn && (pk.global != s.keyPopupGlobal || pk.wantsFn != s.keyPopupWantsFn))
			s.notes += " popup keys: by its use differs from the pattern's;";
		if (pf && !s.keyPopupWantsFn) {
			s.keyPopupGlobal = pk.global;
			s.keyPopupWantsFn = pk.wantsFn;
		}
		s.popupLayoutFound = pf && s.keyPopupGlobal == pk.global && s.keyPopupWantsFn == pk.wantsFn;
		if (s.popupLayoutFound) {
			s.popHost = pk.host;
			s.popWindow = pk.window;
			s.popSlot = pk.slot;
			s.popType = pk.type;
		} else {
			s.notes += " popup key layout: not found;";
		}
	}
	{
		uint32_t rec = 0, fl = 0;
		s.itemLayoutFound = ItemFieldsByUse(rec, fl);
		s.oItemRecord = rec;
		s.oItemFlags = fl;
		if (!s.itemLayoutFound) s.notes += " item record or flags: not found;";
		s.oItemTitle = ItemTitleByUse(s);
		if (!s.oItemTitle) s.notes += " palette titles unavailable;";
		s.oItemKey = ItemKeyByStore();
		if (!s.oItemKey) s.notes += " item hotkey field: not found;";
	}
	{
		ImageLayout L;
		s.imageLayoutFound = ImageLayoutByBlit(L);
		// One note if the blit isn't recognised (all six then 2023-2027's).
		pick(s.oImgSize, L.size, 0x40, "image fields");
		pick(s.oImgRect, L.size ? L.rect : 0x48, 0x48, "image rectangle");
		pick(s.oImgHolder, L.size ? L.holder : 0x90, 0x90, "image pixels' holder");
		pick(s.oImgPixels, L.size ? L.pixels : 0x40, 0x40, "image pixels");
		pick(s.oImgBpp, L.size ? L.bpp : 0xA0, 0xA0, "image bits");
		pick(s.oImgStride, L.size ? L.stride : 0xA4, 0xA4, "image row bytes");
	}
	// The canvas (overlay, Auto Fit) needs the document, window image and
	// projection; everything above (menus, popups, hotkeys) is found without
	// them, so a ZBrush whose canvas Jef can't read keeps those.
	// The document and the camera's offsets as ZScript's TransformGet reads
	// them (any ZBrush: the byte patterns below are 2023's).
	uintptr_t tgDoc = 0;
	uint32_t tgPos = 0, tgScale = 0;
	if (FromTransformGet(tgDoc, tgPos, tgScale)) {
		if (a && a != tgDoc)
			s.notes += " document: TransformGet's differs from the pattern's;";
		a = a ? a : tgDoc;
	}
	if (const uintptr_t w = WindowImageByBlit()) {
		if (b && b != w)
			s.notes += " window image: the blit's differs from the pattern's;";
		b = b ? b : w;
	}
	if (const uintptr_t p = ProjectionByUse()) {
		if (c && c != p)
			s.notes += " projection: by its use differs from the pattern's;";
		c = c ? c : p;
	}
	// Hotkeys read the document's busy state even where the canvas can't be
	// (the canvas reads them only once s.ok).
	s.docGlobal = a;
	s.winGlobal = b;
	s.projGlobal = c;
	s.perspectiveItemAt = PerspectiveItemByUse(s);
	if (!s.perspectiveItemAt) s.notes += " Perspective switch: not linked to projection options;";
	s.oDocBusy = a ? BusyByUse(a) : 0;
	if (a && !s.oDocBusy)
		s.notes += " document busy state: not found (no hotkeys run by Jef);";
	if (!a || !b || !c) {
		s.why = "ZBrush " + s.version + " is not one Jef can read:" + s.notes;
		return false;
	}
	s.docGlobal = a;
	s.winGlobal = b;
	s.projGlobal = c;
	// Field offsets, read from ZBrush's instructions that use them, each
	// checked by what else those instructions do. Each must be found: none is
	// assumed from 2023.1.1 (2022.0.6's camera is 0xA8 earlier).
	// The view: mov rdx,[g_ZDocument]; mov rcx,[rdx+view]; mov eax,[rcx+..].
	const uintptr_t doc = s.docGlobal;
	s.oDocView = static_cast<uint32_t>(FindOne("view offset", "48 8B 15 ? ? ? ? 48 8B 8A ? ? ? ? 8B 81", [doc](uintptr_t t) -> uintptr_t {
		const uint32_t o = Disp32(t + 10);
		return RipTarget(t, 3, 7) == doc && o >= 0x100 && o < 0x10000 && !(o & 7) ? o : 0;
	}));
	// The camera's position and scale, each read as x, y, z: mov rax,
	// [g_ZDocument]; movss xmm0,[rax+o]; movss [rsp+..],xmm0; movss xmm1,
	// [rax+o+4]; movss [rsp+..],xmm1; (xorps xmm1,xmm1 before the scale's z)
	// movss xmm0,[rax+o+8].
	auto xyz = [doc](uintptr_t t, int zAt) -> uintptr_t {
		const uint32_t o = Disp32(t + 11);
		return RipTarget(t, 3, 7) == doc && o >= 0x100 && o < 0x10000 && Disp32(t + 25) == o + 4 && Disp32(t + zAt) == o + 8 ? o : 0;
	};
	s.oCamPos = static_cast<uint32_t>(FindOne("camera position offset",
		"48 8B 05 ? ? ? ? F3 0F 10 80 ? ? ? ? F3 0F 11 44 24 ? F3 0F 10 88 ? ? ? ? F3 0F 11 4C 24 ? F3 0F 10 80 ? ? ? ? EB",
		[&](uintptr_t t) { return xyz(t, 39); }));
	s.oCamScale = static_cast<uint32_t>(FindOne("camera scale offset",
		"48 8B 05 ? ? ? ? F3 0F 10 80 ? ? ? ? F3 0F 11 44 24 ? F3 0F 10 88 ? ? ? ? F3 0F 11 4C 24 ? 0F 57 C9 F3 0F 10 80",
		[&](uintptr_t t) { return xyz(t, 42); }));
	if (tgDoc == a && tgPos) {
		if ((s.oCamPos && s.oCamPos != tgPos) || (s.oCamScale && s.oCamScale != tgScale))
			s.notes += " camera: TransformGet's offsets differ from the patterns';";
		s.oCamPos = s.oCamPos ? s.oCamPos : tgPos;
		s.oCamScale = s.oCamScale ? s.oCamScale : tgScale;
	}
	// The view's fields from CanvasZoomSet and the view's layout; the
	// historical 2023-2027 values if they don't read (shown as such in the
	// Compatibility Check).
	{
		ViewFields vf;
		s.viewLayoutFound = ViewFieldsByZoomSet(a, vf);
		if (s.viewLayoutFound && s.oDocView && s.oDocView != vf.docView) {
			s.notes += " view: CanvasZoomSet's view differs from the pattern's;";
			s.viewLayoutFound = false;
		}
		s.oViewSize = s.viewLayoutFound ? vf.size : 0x150;
		s.oViewDocPos = s.viewLayoutFound ? vf.docPos : 0x160;
		s.oViewZoom = s.viewLayoutFound ? vf.zoom : 0x168;
		s.oViewOrigin = s.viewLayoutFound ? vf.origin : 0x16C;
		if (!s.viewLayoutFound)
			s.notes += " view fields: not found in CanvasZoomSet, historical used;";
	}
	// The view by its zoom being read (any ZBrush), checked against the
	// pattern's; the composite image by its depth plane being read.
	if (const uint32_t v = DocFieldBySub(a, static_cast<int32_t>(s.oViewZoom))) {
		if (s.oDocView && s.oDocView != v)
			s.notes += " view: by its zoom differs from the pattern's;";
		s.oDocView = s.oDocView ? s.oDocView : v;
	}
	s.oDocComposite = DocFieldBySub(a, 0x110);
	if (!s.oDocComposite)
		s.notes += " composite image: not found;";
	if (!LayersByUse(a, s.oLayerCur, s.oLayers))
		s.notes += " layers: not found (the finished-frame check not used);";
	// The Thumbnail View's settings and image, read from its own routine.
	{
		ThumbLayout t;
		if (ThumbnailByShape(s.uiGlobal, s.thumbOffGlobal, a, s.oDocView, t)) {
			if (s.thumbImgGlobal && s.thumbImgGlobal != t.imageGlobal)
				s.notes += " thumbnail image: by its routine differs from the pattern's;";
			s.thumbImgGlobal = s.thumbImgGlobal ? s.thumbImgGlobal : t.imageGlobal;
			s.thumbImgInView = t.imageGlobal ? 0 : t.imageInView;
			s.thumbShowAt = t.show;
			s.thumbSizeAt = t.size;
			s.thumbMagAt = t.magnify;
			s.thumbInsetAt = t.inset;
			s.oWinPos = t.winPos;
			s.oWinParent = t.winParent;
			s.oViewRect = t.viewRect;
			s.windowLayoutFound = t.winPos && t.winParent;
		} else {
			s.thumbImgGlobal = 0;
			s.notes += " Thumbnail View and window fields: native routine not recognised;";
		}
	}
	PaletteFieldsByTraversal(s);
	if (!s.oPaletteCount || !s.oPaletteList) s.notes += " palette list: not found in native traversal;";
	if (!s.oDocView || !s.oCamPos || !s.oCamScale || !s.oDocComposite) {
		s.why = "ZBrush " + s.version + ": its view or camera offsets not found;" + s.notes;
		return false;
	}

	s.ok = true;
	if (!CanvasReads()) {
		s.ok = false;
		s.why = "ZBrush " + s.version + ": found, but the document, window image or view do not read as expected;" + s.notes;
		return false;
	}
	return true;
}

// ZBrush's tooltip, in window pixels, while it shows: the tooltip window's
// own rectangle (+72: x0, y0, x1, y1, floats) is its size while it shows and
// empty while not, and it fades by +228 (1 shown, 0 gone); placed at +56
// (x, y) relative to its parents (+104), its size at +64. Read from ZBrush
// with a tooltip up and not. False when none shows or it is not found.
// Checked in 2027.1.0.1's code (the same offsets, nothing to change): its
// tooltip constructor (sub_142036EE0) sets the same fields as 2023's
// (sub_1414DA120: +118h, +144h, +148h, +150h, +21A0h), and its vtable's
// methods line up with 2023's, one slot earlier from 61 on: the size getter
// (2023 slot 64, 2027 slot 63: mov rax,[rcx+40h]) and the shown test (76,
// 75: ucomiss xmm0,[rcx+0E4h]) are the same instructions. +38h/+3Ch and the
// parent at +68h are the base window's, which 2027's Thumbnail routine walks
// the same way.
// A window's place in ZBrush's main window: its position (oWinPos: x, y
// floats) summed up its parents (oWinParent) to the top. False if not sane.
inline bool WinPlace(uintptr_t it, double& x, double& y)
{
	const State& s = S();
	x = y = 0;
	if (!s.oWinPos || !s.oWinParent)
		return false;
	for (int depth = 0; it && depth < 16; ++depth) {
		float px = 0, py = 0;
		if (!Get(it + s.oWinPos, px) || !Get(it + s.oWinPos + 4, py) || !(fabs(px) < 1e5 && fabs(py) < 1e5) || !Get(it + s.oWinParent, it))
			return false;
		x += px;
		y += py;
	}
	return !it;
}

// A window's size (its image size, oImgSize) while its own rectangle
// (oImgRect: x0, y0, x1, y1) is not empty, which it is while not shown.
inline bool WinShownSize(uintptr_t c, float& w, float& h)
{
	const State& s = S();
	float r[4] = {};
	w = h = 0;
	return s.oImgRect && s.oImgSize && Get(c + s.oImgRect, r) && r[2] > r[0] && r[3] > r[1] &&
		Get(c + s.oImgSize, w) && Get(c + s.oImgSize + 4, h) && w > 0 && h > 0 && w < 1e5 && h < 1e5;
}

inline bool Tooltip(int& x0, int& y0, int& x1, int& y1)
{
	const State& s = S();
	uintptr_t t = 0;
	float fade = 0, w = 0, h = 0;
	double x = 0, y = 0;
	if (!s.tooltipGlobal || !Get(s.tooltipGlobal, t) || !t || !Get(t + 228, fade) || !(fade > 0) || !WinShownSize(t, w, h) || !WinPlace(t, x, y))
		return false;
	x0 = static_cast<int>(floor(x));
	y0 = static_cast<int>(floor(y));
	x1 = static_cast<int>(ceil(x + w));
	y1 = static_cast<int>(ceil(y + h));
	return true;
}

struct PointerPosition {
	float x = 0, y = 0;
};

// The native slider record under the pointer's capture. IGet reads the
// numeric type at +0x1a and the value at +0x20 on ZBrush 2023.1.1 and
// 2027.1.0.1. Jef's sliders use the plain value, without percent conversion.
inline uintptr_t CapturedSlider(float& value)
{
	const State& s = S();
	uintptr_t pointer = 0, capture = 0, item = 0;
	uint16_t type = 0;
	if (!s.oPointerCapture || !s.oItemRecord || !s.pointerGlobal ||
		!Get(s.pointerGlobal, pointer) || !pointer || !Get(pointer + s.oPointerCapture, capture) || !capture ||
		!Get(capture + s.oItemRecord, item) || !item || !Get(item + 0x1a, type) ||
		!(type & 6) || (type & 0x4000) || !Get(item + 0x20, value) || !std::isfinite(value))
		return 0;
	return item;
}

inline uintptr_t ReadPointer(PointerPosition& position)
{
	const State& s = S();
	uintptr_t pointer = 0, capture = 0;
	return s.oPointerPosition && s.oPointerCapture && Get(s.pointerGlobal, pointer) && pointer &&
		Get(pointer + s.oPointerCapture, capture) && !capture &&
		Get(pointer + s.oPointerPosition, position) && std::isfinite(position.x) && std::isfinite(position.y) ? pointer : 0;
}

// A scripted button press can leave the pointer over a toolbar item.
// Restore the pre-command position and let ZBrush hit-test it again.
// Only called on the UI thread, when the real mouse stayed still.
inline void RestorePointer(uintptr_t pointer, const PointerPosition& saved)
{
	const State& s = S();
	PointerPosition current;
	if (!pointer || !s.pointerEventFn ||
		ReadPointer(current) != pointer || (current.x == saved.x && current.y == saved.y))
		return;
	// Script playback uses this same pair of stores before hit-testing.
	memcpy(reinterpret_cast<void*>(pointer + s.oPointerPosition), &saved, sizeof saved);
	reinterpret_cast<void(__fastcall*)(uintptr_t, int, int)>(s.pointerEventFn)(pointer, s.pointerMoveEvent, 0);
}

// ZBrush's popups (the menus dropped down from its menu bar), in window
// pixels. ZBrush draws them in its main window, in the layer its tooltip is
// in (the tooltip's parent, +104, over the rest of the window): a menu opens
// in that layer's popup host, which then holds the menu (its first child at
// +112) and has its own rectangle (+72: x0, y0, x1, y1) the menu's size, as
// the tooltip's is while it shows; closed, the host is empty and its
// rectangle 0. Read from ZBrush with menus opened and closed. Each child of
// the layer (first at +112, next at +120) but the tooltip whose own
// rectangle is not empty is open, at its place (+56, summed up the parents
// at +104) and size (+64). Returns how many, up to max.
struct MenuRect {
	int x0, y0, x1, y1;
};
// Match the native object that owns the detached palettes. The popup
// manager found by the open/close routines is that object. The IPalette
// global is the visible strip and can have a different native class.
inline bool IsPaletteBar(uintptr_t w)
{
	uintptr_t bar = 0, barClass = 0, windowClass = 0;
	const auto global = S().popupMgrGlobal;
	return w && global && Get(global, bar) && bar &&
		(w == bar || (Get(bar, barClass) && barClass && Get(w, windowClass) && barClass == windowClass));
}

inline int OpenMenus(MenuRect* out, int max)
{
	const State& s = S();
	uintptr_t tip = 0, layer = 0, c = 0;
	if (!s.oFirstChild || !s.oNextSibling || !s.oWinParent || !s.tooltipGlobal ||
		!Get(s.tooltipGlobal, tip) || !tip || !Get(tip + s.oWinParent, layer) || !layer || !Get(layer + s.oFirstChild, c))
		return 0;
	int n = 0;
	for (int guard = 0; c && guard < 64 && n < max; ++guard) {
		uintptr_t owner = 0;
		if (!Get(c + s.oWinParent, owner) || owner != layer) break;
		float w = 0, h = 0;
		double x = 0, y = 0;
		if (c != tip && WinShownSize(c, w, h) && WinPlace(c, x, y))
			out[n++] = {static_cast<int>(floor(x)), static_cast<int>(floor(y)), static_cast<int>(ceil(x + w)), static_cast<int>(ceil(y + h))};
		if (!Get(c + s.oNextSibling, c))
			break;
	}
	return n;
}

// Find an attached, visible copy of an item's record, including copies
// dragged onto custom shelves. Skip the drop-down layer and detached
// palettes. Clip each level so a child scrolled out of view cannot win.
inline bool ShownItemRect(uintptr_t target, int width, int height, MenuRect& out, uintptr_t* bar = nullptr)
{
	const State& s = S();
	uintptr_t tip = 0, layer = 0;
	if (!target || width <= 0 || height <= 0 || !s.oItemRecord || !s.oWinParent || !s.oWinPos || !s.oFirstChild || !s.oNextSibling ||
		!s.tooltipGlobal || !Get(s.tooltipGlobal, tip) || !tip || !Get(tip + s.oWinParent, layer) || !layer)
		return false;
	uintptr_t root = layer;
	for (int depth = 0; ; ++depth) {
		uintptr_t up = 0;
		if (depth >= 16 || !Get(root + s.oWinParent, up)) return false;
		if (!up) break;
		root = up;
	}
	if (root == layer) return false;
	int remaining = 8192;
	auto visit = [&](auto&& self, uintptr_t parent, int depth, const MenuRect& clip) -> bool {
		uintptr_t child = 0;
		if (depth >= 15 || !Get(parent + s.oFirstChild, child)) return false;
		while (child && remaining-- > 0) {
			uintptr_t owner = 0, item = 0;
			float w = 0, h = 0;
			double x = 0, y = 0;
			if (child != layer && Get(child + s.oWinParent, owner) && owner == parent &&
				WinShownSize(child, w, h) && WinPlace(child, x, y)) {
				const MenuRect r = {std::max(clip.x0, static_cast<int>(floor(x))), std::max(clip.y0, static_cast<int>(floor(y))),
					std::min(clip.x1, static_cast<int>(ceil(x + w))), std::min(clip.y1, static_cast<int>(ceil(y + h)))};
				if (r.x1 > r.x0 && r.y1 > r.y0) {
					if (bar && !*bar && IsPaletteBar(child)) *bar = child;
					if (Get(child + s.oItemRecord, item) && item == target && r.x1 - r.x0 >= 0.5 * w && r.y1 - r.y0 >= 0.5 * h) {
						out = r;
						return true;
					}
					if (self(self, child, depth + 1, r)) return true;
				}
			}
			if (!Get(child + s.oNextSibling, child)) break;
		}
		return false;
	};
	return visit(visit, root, 0, {0, 0, width, height});
}

inline std::string WindowTitle(uintptr_t w)
{
	const State& s = S();
	uintptr_t item = 0, title = 0;
	char text[128] = {};
	if (!w || !s.oItemRecord || !s.oItemTitle || !s.cmdTextAt || !Get(w + s.oItemRecord, item) || !item ||
		!Get(item + s.oItemTitle, title) || !title || !Get(title + s.cmdTextAt, text) || !memchr(text, 0, sizeof text))
		return {};
	std::string name(text);
	if (name.find_first_of("\r\n\t") != std::string::npos) return {};
	name.erase(0, name.find_first_not_of(" |"));
	name.erase(name.find_last_not_of(' ') + 1);
	return name;
}

struct PaletteRoute {
	std::string path;
	uintptr_t tabItem = 0;
};

// Closed palettes are held by the bar, separate from the visible title
// buttons. Match the actual command record, then pair palette and tab by
// name. Order is not stable when palettes are moved or plugins are loaded.
inline PaletteRoute FindPaletteRoute(uintptr_t bar, uintptr_t target, const char* originalPalette)
{
	const State& s = S();
	int count = 0;
	if (!bar || !target || !s.oItemTitle || !s.oFirstChild || !s.oNextSibling || !s.oPaletteCount || !s.oPaletteList ||
		!Get(bar + s.oPaletteCount, count) || count < 1 || count > 256)
		return {};
	PaletteRoute best;
	int budget = 32768;
	auto contains = [&](auto&& self, uintptr_t parent, int depth, std::string& path) -> bool {
		uintptr_t child = 0;
		if (depth >= 16 || !Get(parent + s.oFirstChild, child)) return false;
		while (child && --budget >= 0) {
			uintptr_t owner = 0, item = 0;
			if (!Get(child + s.oWinParent, owner) || owner != parent) return false;
			if (Get(child + s.oItemRecord, item) && item == target) return true;
			if (self(self, child, depth + 1, path)) {
				const std::string group = WindowTitle(child);
				if (!group.empty()) path = " > " + group + path;
				return true;
			}
			if (!Get(child + s.oNextSibling, child)) return false;
		}
		return false;
	};
	for (int i = 0; i < count && budget >= 0; ++i) {
		uintptr_t palette = 0, tab = 0;
		std::string groups;
		if (!Get(bar + s.oPaletteList + i * sizeof(uintptr_t), palette) || !palette || !contains(contains, palette, 0, groups))
			continue;
		const std::string name = WindowTitle(palette);
		if (name.empty() || !Get(bar + s.oFirstChild, tab)) continue;
		for (int n = 0; tab && n < 256; ++n) {
			uintptr_t item = 0, parent = 0;
			float w = 0, h = 0;
			if (Get(tab + s.oWinParent, parent) && parent == bar && WinShownSize(tab, w, h) &&
				Get(tab + s.oItemRecord, item) && item && !_stricmp(name.c_str(), WindowTitle(tab).c_str())) {
				best = {name + groups, item};
				// Prefer a user's copy when both menus contain the command.
				if (_stricmp(name.c_str(), originalPalette)) return best;
				break;
			}
			if (!Get(tab + s.oNextSibling, tab)) break;
		}
	}
	return budget < 0 ? PaletteRoute{} : best;
}

// Closes ZBrush's open popup (a menu dropped down from its menu bar), as
// ZBrush itself does: while its open? routine says one is open, its close
// routine with the menu manager. ZBrush's UI thread only. True if one was.
inline bool ClosePopups()
{
	const State& s = S();
	uintptr_t mgr = 0;
	if (!s.popupCloseFn || !s.popupOpenFn || !s.popupMgrGlobal || !Get(s.popupMgrGlobal, mgr) || !mgr)
		return false;
	const auto open = reinterpret_cast<bool(__fastcall*)()>(s.popupOpenFn);
	const auto close = reinterpret_cast<void(__fastcall*)(uintptr_t)>(s.popupCloseFn);
	bool closed = false;
	for (int i = 0; i < 8 && open(); ++i) {
		close(mgr);
		closed = true;
	}
	return closed;
}

// The top of ZBrush's menu bar, in window (client) pixels: where ZBrush's own
// title bar (its name, the minimise, maximise and close buttons) ends. An
// interface item's position is at +56 (x, y floats), relative to its parent
// at +104, as sub_1405529A0 sums them. False if not found or not sane.
inline bool MenuBarTop(int& y)
{
	const State& s = S();
	uintptr_t it = 0;
	if (!s.menuBarGlobal || !Get(s.menuBarGlobal, it) || !it)
		return false;
	double x = 0, sum = 0;
	if (!WinPlace(it, x, sum) || sum < 1 || sum > 300)
		return false;
	y = static_cast<int>(floor(sum + 0.5));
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

// Runs a ZScript command handler (IPress or IUnPress) on a command holding
// only its item path, where the handler reads it ([cmd+cmdPtrAt]+cmdTextAt,
// read from the handlers themselves: CommandPath).
inline bool Command(uintptr_t handler, const char* path)
{
	const State& s = S();
	alignas(16) static unsigned char command[0x400];
	static char text[512];
	const size_t n = strlen(path) + 1;
	if (!handler || !s.cmdPtrAt || s.cmdPtrAt + 8 > sizeof command || s.cmdTextAt + n > sizeof text)
		return false;
	memset(command, 0, sizeof command);
	memset(text, 0, sizeof text);
	memcpy(text + s.cmdTextAt, path, n);
	*reinterpret_cast<char**>(command + s.cmdPtrAt) = text;
	reinterpret_cast<int(__fastcall*)(void*)>(handler)(command);
	return true;
}

// Presses one of ZBrush's interface items by its path ("Layer:Clear"), as
// [IPress, path] in a script does: ZBrush's own IPress, given a command whose
// item path (at [+0xB0]+28) is path. Only items that exist (looked up first,
// as IPress would: it reports a missing one through the script running it,
// and there is none). ZBrush's UI thread only, outside its drawing. False if
// not found.
inline bool PressItem(const char* path)
{
	const State& s = S();
	if (!s.ipressFn || !s.findItemFn || !path || strlen(path) > 200)
		return false;
	if (!reinterpret_cast<uintptr_t(__fastcall*)(const char*)>(s.findItemFn)(path))
		return false;
	return Command(s.ipressFn, path);
}

// Greys an item (on false) or gives it back, as [IEnable] / [IDisable] in a
// script: ZBrush's own handlers, on a command holding the path. Only items
// that exist. ZBrush's UI thread only, outside its drawing. False if not
// found.
inline bool EnableItem(const char* path, bool on)
{
	const State& s = S();
	const uintptr_t fn = on ? s.ienableFn : s.idisableFn;
	if (!fn || !s.findItemFn || !path || strlen(path) > 200)
		return false;
	if (!reinterpret_cast<uintptr_t(__fastcall*)(const char*)>(s.findItemFn)(path))
		return false;
	return Command(fn, path);
}

// The path of the ZBrush item a hotkey (as IGetHotkey gives it: the key's
// character, +256 Shift, +512 Ctrl, +1024 Alt) belongs to, from ZBrush's own
// hotkey tables (yours first, then its standard ones), as ZBrush asks when you
// assign a key, into out (empty if none). False if the tables are not found.
// ZBrush's UI thread only.
inline bool HotkeyOwner(int code, char* out, size_t n)
{
	const State& s = S();
	if (n)
		out[0] = 0;
	if (!s.hotkeyOwnerFn || n < 2)
		return false;
	if (code <= 0)
		return true;
	using Owner = const char*(__fastcall*)(uintptr_t table, uintptr_t key);
	const uintptr_t globals[2] = {s.hotkeyUserGlobal, s.hotkeyStdGlobal};
	for (uintptr_t g : globals) {
		const uintptr_t table = *reinterpret_cast<const uintptr_t*>(g);
		if (!table)
			continue;
		const char* path = reinterpret_cast<Owner>(s.hotkeyOwnerFn)(table, static_cast<uintptr_t>(code));
		if (path && Readable(path, 1) && *path) {
			strncpy_s(out, n, path, _TRUNCATE);
			return true;
		}
	}
	return true;
}

// Visit ZBrush's attached controls and the palettes a menu bar holds
// while they are closed. Native window traversal is for the UI thread.
template<class Visit>
inline bool VisitUiItems(Visit visit)
{
	const State& s = S();
	uintptr_t top = 0;
	if (!s.tooltipGlobal || !s.oWinParent || !s.oItemRecord || !s.oFirstChild || !s.oNextSibling || !Get(s.tooltipGlobal, top) || !top)
		return false;
	for (int depth = 0; ; ++depth) {
		uintptr_t up = 0;
		if (depth >= 32 || !Get(top + s.oWinParent, up)) return false;
		if (!up) break;
		top = up;
	}
	std::vector<uintptr_t> todo = {top};
	int seen = 0;
	while (!todo.empty() && seen++ < 200000) {
		const uintptr_t w = todo.back();
		todo.pop_back();
		uintptr_t item = 0;
		if (Get(w + s.oItemRecord, item) && item && !visit(item, w)) return true;
		uintptr_t child = 0;
		if (Get(w + s.oFirstChild, child))
			for (int guard = 0; child && guard < 4096; ++guard) {
				uintptr_t owner = 0;
				if (!Get(child + s.oWinParent, owner) || owner != w) break;
				todo.push_back(child);
				if (!Get(child + s.oNextSibling, child)) break;
			}
		int held = 0;
		if (s.oPaletteCount && s.oPaletteList && IsPaletteBar(w) && Get(w + s.oPaletteCount, held) && held > 0 && held < 4096)
			for (int i = 0; i < held; ++i) {
				uintptr_t palette = 0, parent = 1;
				if (Get(w + s.oPaletteList + sizeof(uintptr_t) * i, palette) && palette && Get(palette + s.oWinParent, parent) && !parent)
					todo.push_back(palette);
			}
	}
	return true;
}

inline void ItemPath(uintptr_t item, uintptr_t window, char (&path)[512])
{
	const auto fn = S().itemPathFn;
	if (!fn || !item || !window) return;
	using PathFn = char*(__fastcall*)(uintptr_t item, uintptr_t window, char* buf, char full, uintptr_t zero);
	reinterpret_cast<PathFn>(fn)(item, window, path, 1, 0);
	path[255] = 0;
}

// Every ZBrush item a hotkey is on. Returns how many, or -1 if the window
// tree or native path reader is unavailable.
inline int ItemsWithKey(int code, char (*out)[256], int max)
{
	if (!S().itemPathFn || !S().oPaletteCount || !S().oPaletteList || !S().oItemKey) return -1;
	int count = 0;
	const bool ok = VisitUiItems([&](uintptr_t item, uintptr_t window) {
		if (code <= 0 || count >= max) return false;
		uint16_t key = 0;
		if (!Get(item + S().oItemKey, key) || key != code) return true;
		alignas(16) char path[512] = {};
		ItemPath(item, window, path);
		if (!path[0]) return true;
		for (int i = 0; i < count; ++i)
			if (!strcmp(out[i], path)) return true;
		strcpy_s(out[count++], 256, path);
		return true;
	});
	return ok ? count : -1;
}

// An item's record (its window's +168), looked up by path as IPress does; 0
// if not found. ZBrush's UI thread only. The record's +0xA8, +28 (flags) and
// +26 are checked in 2027.1.0.1 (the same, nothing to change): its key
// handling (sub_1408E6550) does mov rcx,[w+0A8h]; movzx [rcx+1Ah]; movzx
// [rcx+1Ch]; and al,28h, and cmp [doc+600h] (oDocBusy) as 2023's
// (sub_1403F9AE0) does.
inline uintptr_t HotkeyItem(const char* path)
{
	const State& s = S();
	if (!s.findItemFn || !path)
		return 0;
	const uintptr_t w = reinterpret_cast<uintptr_t(__fastcall*)(const char*)>(s.findItemFn)(path);
	uintptr_t item = 0;
	return w && s.oItemRecord && Get(w + s.oItemRecord, item) ? item : 0;
}

inline uintptr_t PerspectiveItem()
{
	const State& s = S();
	uintptr_t table = 0, item = 0;
	return s.perspectiveItemAt && s.uiGlobal && Get(s.uiGlobal, table) && table &&
		Get(table + s.perspectiveItemAt, item) ? item : 0;
}

// Cache the discovered command path, but verify that ZBrush still maps it
// to the same record after a custom UI or project is loaded.
inline bool PerspectivePath(char (&path)[256])
{
	path[0] = 0;
	const uintptr_t wanted = PerspectiveItem();
	if (!wanted || !S().itemPathFn || !S().findItemFn) return false;
	static char cached[256] = {};
	if (cached[0] && HotkeyItem(cached) == wanted) {
		strcpy_s(path, cached);
		return true;
	}
	cached[0] = 0;
	VisitUiItems([&](uintptr_t item, uintptr_t window) {
		if (item != wanted) return true;
		alignas(16) char candidate[512] = {};
		ItemPath(item, window, candidate);
		if (!candidate[0] || HotkeyItem(candidate) != wanted) return true;
		strcpy_s(cached, candidate);
		strcpy_s(path, candidate);
		return false;
	});
	return path[0] != 0;
}

// Whether ZBrush would run an item for its hotkey now, by ZBrush's own test
// (sub_1403F9AE0, as a key matches an item): the item's flags (+28) have
// 0x08 and not 0x20, and the document's +1528 is 0 or the item's +26 has
// 0x800. Reads only: any thread.
inline bool ItemCanRun(uintptr_t item)
{
	uintptr_t doc = 0;
	if (!S().docGlobal || !Get(S().docGlobal, doc))
		return false;
	uint8_t flags = 0;
	uint16_t extra = 0;
	int busy = 0;
	if (!item || !S().oDocBusy || !S().oItemFlags || !Get(item + S().oItemFlags, flags) || !Get(item + S().oItemFlags - 2, extra) || !doc || !Get(doc + S().oDocBusy, busy))
		return false;
	// A switch that is on goes off only by IUnPress: without it Jef can't
	// run it, and the key stays ZBrush's.
	if ((flags & 1) && !S().iunpressFn)
		return false;
	return (flags & 0x28) == 8 && (!busy || (extra & 0x800));
}

// Runs an item as its hotkey does: a switch that is on (its record's +28 bit
// 1, which IPress tests) goes off by ZScript's IUnPress, anything else is
// pressed by IPress (which only ever turns a switch on: sub_1403D84E0 leaves
// one that is on). Calling ZBrush's hotkey routine itself (sub_1403F9AE0,
// build 335) changed nothing: it needs the state its key handling sets up.
// ZBrush's UI thread only. False if not found.
inline bool RunHotkey(const char* path)
{
	const State& s = S();
	if (!s.ipressFn || !s.findItemFn || !path || strlen(path) > 200)
		return false;
	const uintptr_t w = reinterpret_cast<uintptr_t(__fastcall*)(const char*)>(s.findItemFn)(path);
	uintptr_t item = 0;
	uint8_t flags = 0;
	if (!w || !s.oItemRecord || !Get(w + s.oItemRecord, item) || !item || !Get(item + s.oItemFlags, flags))
		return false;
	// IPress would leave a switch that is on as it is.
	if ((flags & 1) && !s.iunpressFn)
		return false;
	return Command((flags & 1) ? s.iunpressFn : s.ipressFn, path);
}

// True when ZBrush would give this key to something being typed in rather
// than to its items' hotkeys, by the checks its key handling makes first: a
// hotkey being assigned, a text box with the keys, or an open popup of type
// 3Ah that wants the key (sub_14055C630, which only reads). code as ZBrush
// makes it (the character, +256 Shift, +512 Ctrl, +1024 Alt). Any thread.
inline bool KeysToText(int code)
{
	// Any of the three not found, or not readable: Jef can't tell, so the
	// key is ZBrush's (true), never taken while something may be typed in.
	const State& s = S();
	if (!s.keyAssignGlobal || !s.keyFocusGlobal || !s.keyPopupGlobal || !s.keyPopupWantsFn)
		return true;
	uintptr_t v = 0, f = 0, popup = 0;
	if (!Get(s.keyAssignGlobal, v) || v || !Get(s.keyFocusGlobal, f) || f || !Get(s.keyPopupGlobal, popup))
		return true;
	uintptr_t a = 0, w = 0, vt = 0, typeFn = 0;
	if (!s.popHost || !s.popWindow || !s.popType)
		return true;
	if (!popup || !Get(popup + s.popHost, a) || !a || !Get(a + s.popWindow, w) || !w)
		return false;  // no popup with a window
	if (!Get(w, vt) || !Get(vt + s.popSlot, typeFn) || typeFn < s.codeLo || typeFn >= s.codeHi)
		return true;
	if (reinterpret_cast<int(__fastcall*)(uintptr_t)>(typeFn)(w) != static_cast<int>(s.popType))
		return false;
	return reinterpret_cast<bool(__fastcall*)(uintptr_t, int)>(s.keyPopupWantsFn)(w, code);
}

// True while ZBrush's screensaver shows. Only meaningful on ZBrush's UI
// thread, in a message it dispatched: the byte is 1 only inside the idle
// check, and nothing else in it dispatches messages.
inline bool ScreensaverOn()
{
	// One byte through Get: Readable's VirtualQuery took 4 ms in 2027 (its
	// image is large), every blit (build 395's timing).
	const uintptr_t g = S().idleBusyGlobal;
	unsigned char on = 0;
	return g && Get(g, on) && on != 0;
}

}  // namespace zbn
