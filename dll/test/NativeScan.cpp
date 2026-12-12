// Checks a ZBrush version without running it: maps its ZBrush.exe (or an
// unpacked dump of one, as the 2023 exe on disk is packed) at its own base
// and runs Jef's own resolver (zbn::Resolve, ZbNative.h) over it, then
// prints what was found and what was not. None of ZBrush's code is run.
//   NativeScan.exe "C:\Program Files\Maxon ZBrush 2027\ZBrush.exe"
//   NativeScan.exe dump.exe --dump     (a memory dump: already laid out)
// Exit code 0 when every lookup was found.
#include "../ZbNative.h"
#include <cstdio>

static unsigned char* Map(const wchar_t* path, bool dumped)
{
	HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	if (f == INVALID_HANDLE_VALUE)
		return nullptr;
	LARGE_INTEGER size;
	GetFileSizeEx(f, &size);
	std::vector<unsigned char> file(static_cast<size_t>(size.QuadPart));
	DWORD got = 0;
	for (size_t at = 0; at < file.size(); at += got)
		if (!ReadFile(f, file.data() + at, static_cast<DWORD>(std::min<size_t>(file.size() - at, 1u << 30)), &got, nullptr) || !got)
			break;
	CloseHandle(f);
	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
	const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(file.data() + dos->e_lfanew);
	const size_t image = nt->OptionalHeader.SizeOfImage;
	const uintptr_t want = static_cast<uintptr_t>(nt->OptionalHeader.ImageBase);
	auto* base = static_cast<unsigned char*>(VirtualAlloc(reinterpret_cast<void*>(want), image, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
	if (!base)
		base = static_cast<unsigned char*>(VirtualAlloc(nullptr, image, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
	if (!base)
		return nullptr;
	if (dumped) {
		memcpy(base, file.data(), std::min(image, file.size()));
	} else {
		memcpy(base, file.data(), nt->OptionalHeader.SizeOfHeaders);
		const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
		for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
			if (sec[i].SizeOfRawData && sec[i].PointerToRawData < file.size())
				memcpy(base + sec[i].VirtualAddress, file.data() + sec[i].PointerToRawData,
					std::min<size_t>(std::min(sec[i].SizeOfRawData, std::max(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData)), file.size() - sec[i].PointerToRawData));
	}
	// Not at its own base: its absolute pointers moved by the difference (what
	// Jef reads is RIP-relative, but the version resource is not affected).
	const auto* mnt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const intptr_t delta = reinterpret_cast<intptr_t>(base) - static_cast<intptr_t>(want);
	const IMAGE_DATA_DIRECTORY& rel = mnt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
	if (delta && rel.VirtualAddress && rel.Size)
		for (auto* b = reinterpret_cast<IMAGE_BASE_RELOCATION*>(base + rel.VirtualAddress);
			 reinterpret_cast<unsigned char*>(b) < base + rel.VirtualAddress + rel.Size && b->SizeOfBlock;
			 b = reinterpret_cast<IMAGE_BASE_RELOCATION*>(reinterpret_cast<unsigned char*>(b) + b->SizeOfBlock)) {
			const WORD* e = reinterpret_cast<const WORD*>(b + 1);
			for (size_t i = 0; i < (b->SizeOfBlock - sizeof *b) / 2; ++i)
				if ((e[i] >> 12) == IMAGE_REL_BASED_DIR64)
					*reinterpret_cast<intptr_t*>(base + b->VirtualAddress + (e[i] & 0xFFF)) += delta;
		}
	// Its code executable (Jef looks for patterns only in executable memory).
	const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(mnt);
	for (int i = 0; i < mnt->FileHeader.NumberOfSections; ++i) {
		DWORD old;
		if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)
			VirtualProtect(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, PAGE_EXECUTE_READWRITE, &old);
	}
	return base;
}

int wmain(int argc, wchar_t** argv)
{
	if (argc < 2) {
		fwprintf(stderr, L"NativeScan.exe <ZBrush.exe or dump> [--dump]\n");
		return 2;
	}
	const bool dumped = argc > 2 && wcscmp(argv[2], L"--dump") == 0;
	// A dump's import slots hold the system DLLs' addresses (the same in every
	// process until Windows restarts): loaded here so they can be matched.
	LoadLibraryA("gdi32.dll");
	unsigned char* base = Map(argv[1], dumped);
	if (!base) {
		fwprintf(stderr, L"could not map %s\n", argv[1]);
		return 2;
	}
	{
		// What Jef's script waits for as ZBrush starts: must be quick.
		const DWORD t = GetTickCount();
		const bool mb = zbn::ResolveMenuBar(reinterpret_cast<HMODULE>(base));
		printf("ResolveMenuBar: %lu ms, %s (bar 0x%llx, layout 0x%llx)\n", GetTickCount() - t, mb ? "found" : "NOT FOUND",
			static_cast<unsigned long long>(zbn::S().menuBarGlobal ? zbn::S().menuBarGlobal - zbn::S().lo + 0x140000000ull : 0),
			static_cast<unsigned long long>(zbn::S().layoutFn ? zbn::S().layoutFn - zbn::S().lo + 0x140000000ull : 0));
		zbn::S().menuBarGlobal = zbn::S().layoutFn = 0;  // Resolve finds them as usual
	}
	const DWORD t0 = GetTickCount();
	zbn::Resolve(reinterpret_cast<HMODULE>(base));
	printf("Resolve: %lu ms\n", GetTickCount() - t0);
	const zbn::State& s = zbn::S();
	printf("Perspective switch table slot: +0x%x\n", s.perspectiveItemAt);
	printf("palette titles: field +0x%x text +0x%x\n", s.oItemTitle, s.cmdTextAt);
	printf("window links: +0x%x, +0x%x; palette count/list: +0x%x, +0x%x\n",
		s.oFirstChild, s.oNextSibling, s.oPaletteCount, s.oPaletteList);
	printf("view fields (%s): size +0x%x, doc in view +0x%x, zoom +0x%x, origin +0x%x; item hotkey +0x%x\n",
		s.viewLayoutFound ? "found" : "HISTORICAL", s.oViewSize, s.oViewDocPos, s.oViewZoom, s.oViewOrigin, s.oItemKey);
	{
		// Each of the slower lookups on its own (Resolve runs on ZBrush's UI
		// thread as it starts: it must stay quick).
		zbn::CodeIndex();
		auto timed = [](const char* name, auto f) {
			const DWORD t = GetTickCount();
			f();
			printf("  %-24s %lu ms\n", name, GetTickCount() - t);
		};
		timed("ImageLayoutByBlit", [] { zbn::ImageLayout L; zbn::ImageLayoutByBlit(L); });
		timed("ItemFieldsByUse", [] { uint32_t a, b; zbn::ItemFieldsByUse(a, b); });
		timed("PopupsByUse", [] { uintptr_t a, b, c; zbn::PopupsByUse(a, b, c); });
		timed("KeyHandler+PopupKeys", [] { uintptr_t a, b, h; zbn::KeyHandlerGlobals(a, b, &h); zbn::PopupKeys p; zbn::PopupKeysByUse(h, p); });
		timed("ThumbnailByShape", [&] { zbn::ThumbLayout t; zbn::ThumbnailByShape(s.uiGlobal, s.thumbOffGlobal, s.docGlobal, s.oDocView, t); });
		timed("LayersByUse", [&] { uint32_t a, b; zbn::LayersByUse(s.docGlobal, a, b); });
		timed("FromTransformGet", [] { uintptr_t d; uint32_t p, q; zbn::FromTransformGet(d, p, q); });
		timed("WindowImageByBlit", [] { zbn::WindowImageByBlit(); });
		timed("HotkeyOwnerByUse", [] { uintptr_t a, b, c; zbn::HotkeyOwnerByUse(a, b, c); });
		timed("ViewFieldsByZoomSet", [&] { zbn::ViewFields v; zbn::ViewFieldsByZoomSet(s.docGlobal, v); });
		timed("ItemKeyByStore", [] { zbn::ItemKeyByStore(); });
	}
	printf("ZBrush %s, image %p, %lu functions\n", s.version.c_str(), base, s.fnCount);
	int missing = s.oItemTitle && s.cmdTextAt && s.perspectiveItemAt && s.oFirstChild && s.oNextSibling && s.oPaletteCount && s.oPaletteList &&
		s.viewLayoutFound && s.oItemKey ? 0 : 1;
	auto show = [&](const char* name, uintptr_t v, bool isOffset = false) {
		missing += !v;
		if (!v)
			printf("  %-22s MISSING\n", name);
		else if (isOffset)
			printf("  %-22s +0x%llx\n", name, static_cast<unsigned long long>(v));
		else
			printf("  %-22s 0x%llx\n", name, static_cast<unsigned long long>(v - s.lo + 0x140000000ull));
	};
	show("document", s.docGlobal);
	show("window image", s.winGlobal);
	show("projection", s.projGlobal);
	{
		uintptr_t d = 0;
		uint32_t p = 0, sc = 0;
		if (zbn::FromTransformGet(d, p, sc))
			printf("  (TransformGet: document 0x%llx, position +0x%x, scale +0x%x)\n", static_cast<unsigned long long>(d - s.lo + 0x140000000ull), p, sc);
	}
	show("view offset", s.oDocView, true);
	show("composite offset", s.oDocComposite, true);
	show("busy offset", s.oDocBusy, true);
	show("layers at", s.oLayers, true);
	show("  current layer at", s.oLayerCur, true);
	show("camera position", s.oCamPos, true);
	show("camera scale", s.oCamScale, true);
	show("menu bar", s.menuBarGlobal);
	show("menu bar layout", s.layoutFn);
	show("interface items", s.uiGlobal);
	show("thumbnail mode", s.thumbOffGlobal);
	if (s.thumbImgInView)
		show("thumbnail image (view)", s.thumbImgInView, true);
	else
		show("thumbnail image", s.thumbImgGlobal);
	show("thumbnail show at", s.thumbShowAt, true);
	show("  size at", s.thumbSizeAt, true);
	show("  magnify at", s.thumbMagAt, true);
	show("  inset at", s.thumbInsetAt, true);
	show("screensaver", s.idleBusyGlobal);
	show("IPress", s.ipressFn);
	show("item lookup", s.findItemFn);
	show("IUnPress", s.iunpressFn);
	show("command path at", s.cmdPtrAt, true);
	show("  then text at", s.cmdTextAt, true);
	show("tooltip", s.tooltipGlobal);
	show("script button pointer", s.scriptPointerFn);
	show("native pointer", s.pointerGlobal);
	show("pointer coordinates", s.oPointerPosition, true);
	show("pointer capture", s.oPointerCapture, true);
	show("pointer dispatch", s.pointerEventFn);
	show("popup manager", s.popupMgrGlobal);
	show("popup open?", s.popupOpenFn);
	show("popup close", s.popupCloseFn);
	show("hotkeys (yours)", s.hotkeyUserGlobal);
	show("hotkeys (standard)", s.hotkeyStdGlobal);
	show("hotkey owner", s.hotkeyOwnerFn);
	show("item path", s.itemPathFn);
	show("hotkey assigning", s.keyAssignGlobal);
	show("text box", s.keyFocusGlobal);
	show("popup (keys)", s.keyPopupGlobal);
	show("popup wants key", s.keyPopupWantsFn);
	// Each lookup by meaning on its own (they back up, or replace, 2023's
	// byte patterns): each must find the same as what was resolved above.
	printf("by meaning:\n");
	auto va = [&](uintptr_t v) { return static_cast<unsigned long long>(v ? v - s.lo + 0x140000000ull : 0); };
	auto same = [&](const char* name, uintptr_t got, uintptr_t want) {
		printf("  %-22s 0x%llx %s\n", name, va(got), !got ? "NOT FOUND" : got == want ? "agrees" : want ? "DIFFERS" : "(no pattern to compare)");
		missing += !got || (want && got != want);
	};
	{
		uintptr_t d = 0;
		uint32_t p = 0, sc = 0;
		zbn::FromTransformGet(d, p, sc);
		same("document", d, s.docGlobal);
		printf("  %-22s +0x%x +0x%x %s\n", "camera pos, scale", p, sc, p && p == s.oCamPos && sc == s.oCamScale ? "agrees" : "CHECK");
	}
	if (s.docGlobal) {
		const uint32_t v = zbn::DocFieldBySub(s.docGlobal, static_cast<int32_t>(s.oViewZoom)), c = zbn::DocFieldBySub(s.docGlobal, 0x110);
		printf("  %-22s +0x%x %s\n", "view (by its zoom)", v, v && v == s.oDocView ? "agrees" : "CHECK");
		printf("  %-22s +0x%x %s\n", "composite (by depth)", c, c ? "found" : "NOT FOUND");
		missing += !v || v != s.oDocView || !c;
	}
	same("window image", zbn::WindowImageByBlit(), s.winGlobal);
	same("projection", zbn::ProjectionByUse(), s.projGlobal);
	same("tooltip", zbn::TooltipByInit(), s.tooltipGlobal);
	same("Lightbox", zbn::LightboxByInit(), s.thumbOffGlobal);
	{
		uintptr_t busy = 0, ui = 0;
		zbn::ScreensaverByUse(busy, ui);
		same("screensaver", busy, s.idleBusyGlobal);
		same("interface items", ui, s.uiGlobal);
	}
	{
		zbn::ThumbLayout t;
		zbn::ThumbnailByShape(s.uiGlobal, s.thumbOffGlobal, s.docGlobal, s.oDocView, t);
		same("Thumbnail routine", t.fn, 0);
		if (t.imageGlobal)
			same("thumbnail image", t.imageGlobal, s.thumbImgGlobal);
		else
			printf("  %-22s +0x%x (in the view)\n", "thumbnail image", t.imageInView);
	}
	same("menu bar", zbn::MenuBarByIPalette(), s.menuBarGlobal);
	same("menu bar layout", zbn::LayoutByIHide(), s.layoutFn);
	{
		uintptr_t tb = 0, as = 0;
		zbn::KeyHandlerGlobals(tb, as);
		same("text box", tb, s.keyFocusGlobal);
		same("hotkey assigning", as, s.keyAssignGlobal);
	}
	{
		uintptr_t u = 0, st = 0, o = 0;
		zbn::HotkeyOwnerByUse(u, st, o);
		same("hotkeys (yours)", u, s.hotkeyUserGlobal);
		same("hotkeys (standard)", st, s.hotkeyStdGlobal);
		same("hotkey owner", o, s.hotkeyOwnerFn);
		same("item path", o ? zbn::ItemPathByUse(o) : 0, s.itemPathFn);
	}
	{
		// Fields Jef used to take as fixed (2023-2027: image 0x40 0x48 0x90 0x40
		// 0xA0 0xA4, window 0x38 0x68 view 0x90, item 0xA8 0x1C, popup 0x70 0x78
		// slot 8 type 0x3A): now read from the code.
		zbn::ImageLayout L;
		const bool il = zbn::ImageLayoutByBlit(L);
		printf("  %-22s size +0x%x rect +0x%x holder +0x%x pixels +0x%x bpp +0x%x row +0x%x %s\n", "image fields", L.size, L.rect, L.holder, L.pixels, L.bpp, L.stride, il ? "found" : "NOT FOUND");
		missing += !il;
		zbn::ThumbLayout t;
		zbn::ThumbnailByShape(s.uiGlobal, s.thumbOffGlobal, s.docGlobal, s.oDocView, t);
		printf("  %-22s position +0x%x parent +0x%x view rect +0x%x %s\n", "window fields", t.winPos, t.winParent, t.viewRect, t.winPos && t.winParent && t.viewRect ? "found" : "NOT FOUND");
		missing += !(t.winPos && t.winParent && t.viewRect);
		uint32_t rec = 0, fl = 0;
		const bool it = zbn::ItemFieldsByUse(rec, fl);
		printf("  %-22s record +0x%x flags +0x%x %s\n", "item fields", rec, fl, it ? "found" : "NOT FOUND");
		missing += !it;
		uintptr_t tb = 0, as = 0, h = 0;
		zbn::KeyHandlerGlobals(tb, as, &h);
		zbn::PopupKeys pk;
		const bool pf = zbn::PopupKeysByUse(h, pk);
		printf("  %-22s host +0x%x window +0x%x slot %u type 0x%x %s\n", "popup (keys) fields", pk.host, pk.window, pk.slot, pk.type, pf ? "found" : "NOT FOUND");
		missing += !pf;
		same("popup (keys)", pk.global, s.keyPopupGlobal);
		same("popup wants key", pk.wantsFn, s.keyPopupWantsFn);
		uintptr_t mg = 0, op = 0, cl = 0;
		zbn::PopupsByUse(mg, op, cl);
		same("popup manager", mg, s.popupMgrGlobal);
		same("popup open?", op, s.popupOpenFn);
		same("popup close", cl, s.popupCloseFn);
	}
	same("IPress", zbn::ZScriptHandler("IPress"), s.ipressFn);
	same("IUnPress", zbn::ZScriptHandler("IUnPress"), s.iunpressFn);
	same("item lookup (IExists)", zbn::FromIExists(), s.findItemFn);
	printf("notes:%s\n", s.notes.empty() ? " none" : s.notes.c_str());
	printf("%d missing\n", missing);
	return missing ? 1 : 0;
}
