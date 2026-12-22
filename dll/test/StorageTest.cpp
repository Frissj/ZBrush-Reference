// Build with build_storage_test.bat. All I/O is confined to a new test folder.
#include "../ReferenceScaler.cpp"
#include <fstream>
#include <chrono>
namespace fs = std::filesystem;
static int failures;
static void Check(bool ok, const char* name)
{
	printf("%s  %s\n", ok ? "PASS" : "FAIL", name);
	failures += !ok;
}
static std::string Read(const std::wstring& p)
{
	std::ifstream in(fs::path(p), std::ios::binary);
	return {std::istreambuf_iterator<char>(in), {}};
}
static void Put(const std::wstring& p, const std::string& data)
{
	fs::create_directories(fs::path(p).parent_path());
	std::ofstream out(fs::path(p), std::ios::binary);
	out << data;
	if (!out) exit(2);
}
static void WaitForIndex()
{
	for (int i = 0; i < 1000; ++i) {
		auto& q = jefindex::Queue();
		{
			std::lock_guard guard(q.mutex);
			if (!q.running && q.jobs.empty()) return;
		}
		Sleep(10);
	}
	Check(false, "index worker finished");
}
static void Reopen(const std::wstring& path)
{
	ZprDone(path, false);
	WaitForIndex();
	ApplyProjectMatches();
}
static uint64_t remoteFree = 100ull << 20, localFree = 100ull << 20;
static bool mounted = true;
static bool Quota(const std::wstring& dir, uint64_t& bytes)
{
	const bool remote = dir == jefstore::State().primary;
	bytes = remote ? remoteFree : localFree;
	return !remote || mounted;
}
static bool SaveText(const std::wstring& path, const std::string& bytes)
{
	return jefstore::WriteFileSafe(path,[&](FILE* f) { fputs(bytes.c_str(),f); },true,bytes.size());
}
static void RecoveryChecks(const std::wstring& base)
{
	using namespace jefstore;
	const Path main = Home();
	auto& state = State();
	Prepare(state.local);
	state.testSpace = Quota;
	TakeNotice();
	const Path file = Settings() + L"quota.txt";
	remoteFree = LowSpace + 1;
	Check(SaveText(file,"saved on H") && TakeNotice().empty(), "no low-space warning at 10 MiB plus one byte");
	remoteFree = LowSpace;
	CheckStorage();
	Check(TakeNotice().find("10 MB") != std::string::npos, "one low-space warning at exactly 10 MiB");
	remoteFree -= 1;
	CheckStorage();
	Check(SaveText(file,"still on H") && TakeNotice().empty() && Read(file)=="still on H", "no repeated warnings, saves still go to H when they fit");
	remoteFree = LowSpace+1;
	CheckStorage();
	remoteFree = 500;
	CheckStorage();
	Check(TakeNotice().find("10 MB") != std::string::npos, "rearms only after space has recovered");
	remoteFree = LowSpace+1;
	CheckStorage();
	const auto big = std::vector<unsigned char>(size_t(LowSpace+2),0x71);
	const auto image = EmbeddedImage(L"large.jpg",big);
	Check(!image.empty() && state.offline && Under(ImagePath(image),state.local) && Size(ImagePath(image))==big.size(),
		"preflight redirects an oversized image even above the warning threshold");
	const auto notice = TakeNotice();
	Check(notice.find("Saving locally")!=std::string::npos && notice.find("10 MB")==std::string::npos,
		"fallback location notice does not claim low space above threshold");
	Check(SaveText(file,"saved locally") && Read(ReadPath(file))=="saved locally" && Read(file)=="still on H",
		"open settings file follows fallback without truncating H");
	const auto conflict = main + L"Settings\\both.txt";
	const auto old = fs::file_time_type::clock::now() - std::chrono::minutes(5);
	Put(conflict,"other PC");
	fs::last_write_time(conflict, old);
	Check(SaveText(conflict,"local edit"),"stage additional change while H full");
	CheckStorage();
	Check(state.offline && !state.pending.empty(), "stay local while recovery still needs more space");
	remoteFree = 100ull << 20;
	CheckStorage();
	Check(!state.offline && state.pending.empty() && Under(ImagePath(image), main) && Size(ImagePath(image))==big.size() &&
		Read(file)=="saved locally","automatic recovery restores images and changed settings");
	Check(Read(conflict)=="local edit" && ReadPath(conflict)==conflict && fs::last_write_time(conflict)>old,
		"newer local edit replaces an unknown older H file at the original path");
	Check(TakeNotice().find("synced")!=std::string::npos && SaveText(conflict,"next save") && Read(conflict)=="next save",
		"later saves target the original file without redirection");
	const auto d = main+L"Boards\\offline.jefboard", mask = main+L"Projects\\fixture\\view0_shape.bin";
	Check(SaveText(d,"first") && SaveText(mask,"old mask"),"save baseline for disconnect");
	mounted = false;
	CheckStorage();
	Check(state.offline && TakeNotice().find("unavailable")!=std::string::npos, "lost drive triggers local mode and notification");
	Check(SaveText(d,"second") && SaveText(d,"third") && Erase(mask) && !File(mask),
		"multiple local edits and a mask reset are visible during disconnection");
	const Path localBoard = ReadPath(d);
	fs::last_write_time(localBoard, old);
	Put(d,"remote edit");
	state.pending.clear(); LoadPending();
	Check(state.pending.size()==2, "pending edits survive queue reload");
	mounted = true;
	CheckStorage();
	Check(!state.offline && Read(d)=="remote edit" && ReadPath(d)==d && Read(localBoard)=="remote edit" && !fs::exists(mask),
		"newer H board wins after restart, refreshes the fallback and applies an unchanged mask reset");
	TakeNotice();
	const auto tie = main+L"Settings\\tie.txt";
	const auto same = main+L"Settings\\equal.txt";
	const auto skew = main+L"Settings\\clock.txt";
	for (const auto& path : {tie, same, skew}) {
		Put(path,"remote");
		fs::last_write_time(path, old);
		mounted = false;
		Check(SaveText(path,path==same ? "remote" : "local"), "queue an offline edit for date comparison");
		TakeNotice();
		const auto cached = ReadPath(path);
		fs::last_write_time(cached, path==skew ? old+std::chrono::hours(24) : old);
		mounted = true;
		CheckStorage();
		const bool warned = TakeNotice().find("both originals")!=std::string::npos;
		Check(!state.offline && state.pending.empty() && ReadPath(path)==path && Read(path)=="remote" &&
			Read(cached)==(path==same ? "remote" : "local") && warned==(path!=same),
			path==same ? "identical files with tied dates sync quietly" :
			path==tie ? "tied dates leave differing originals in place and use H" :
			"a future date cannot force an overwrite");
	}
	Check(SaveText(mask,"saved mask"),"set up an offline reset conflict");
	mounted=false;
	CheckStorage();
	Check(Erase(mask), "queue an offline mask reset");
	Put(mask,"newer mask on H");
	mounted=true;
	CheckStorage();
	Check(!state.offline && Read(ReadPath(mask))=="newer mask on H","offline reset cannot erase a changed mask");
	TakeNotice();

	const Path locked = main+L"Boards\\locked.jefboard";
	Put(locked,"original");
	fs::last_write_time(locked,old);
	mounted=false;
	Check(SaveText(locked,"newer local"),"queue a newer local board");
	const auto stale = state.pending.at(Relative(locked));
	Check(SaveText(locked,"latest") && !RecoverOne(stale) && Read(locked)=="original" && Read(ReadPath(locked))=="latest",
		"an outdated recovery job cannot commit after another local edit");
	HANDLE held = CreateFileW(locked.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	mounted=true;
	CheckStorage();
	Check(held!=INVALID_HANDLE_VALUE && state.offline && Read(locked)=="original" && Read(ReadPath(locked))=="latest" &&
		RawFile(Marker(Relative(locked))), "locked destination leaves both files intact and the save queued");
	if (held!=INVALID_HANDLE_VALUE) CloseHandle(held);
	CheckStorage();
	Check(!state.offline && Read(locked)=="latest" && !RawFile(Marker(Relative(locked))), "retry replaces only the older file");
	Check(!fs::exists(main+L"Recovered") && !fs::exists(main+L"Backups") &&
		!fs::exists(state.local+L"Recovered") && !fs::exists(state.local+L"Backups") &&
		fs::is_empty(state.local+L"Pending"), "sync creates no recovery or backup folders and clears completed markers");
	TakeNotice();
	remoteFree=0;
	Check(SaveText(file,"zero quota") && state.offline && Read(ReadPath(file))=="zero quota",
		"zero quota retries the actual save locally");
	CheckStorage();
	Check(state.offline && !state.pending.empty(), "zero quota cannot prematurely return to H");
	remoteFree=100ull<<20;
	CheckStorage();
	Check(!state.offline && Read(file)=="zero quota" && TakeNotice().find("synced")!=std::string::npos,
		"save resumes on H with one recovery notification");
	mounted=false;
	localFree=0;
	Check(!SaveText(file,"this cannot fit") && TakeNotice().find("could not save")!=std::string::npos &&
		Read(file)=="zero quota","both drives unavailable reports failure without losing the last save");
	mounted=true;
	localFree=100ull<<20;
	CheckStorage();
	TakeNotice();
	int calls = 0;
	const Path retry = main + L"Settings\\retry.txt";
	Check(WriteFileSafe(retry, [&](FILE* f) {
		if (!calls++) { fputs("partial", f); SetLastError(ERROR_DISK_FULL); return false; }
		return fputs("complete",f) >= 0;
	}) && calls==2 && state.offline && !RawFile(retry) && Read(ReadPath(retry))=="complete",
		"mid-write disk full retries locally and does not publish partial data");
	CheckStorage();
	Check(!state.offline && Read(retry)=="complete", "mid-write fallback recovers the complete data");
	mounted=false;
	Check(SaveText(main+L"Settings\\restart.txt","waiting for H"), "leave a pending edit for the next process");
	state.testSpace=nullptr;
}

// Model the attached ZBrush window tree with a closed menu and arbitrary
// shelf positions. No host window, hooks or global input are involved.
static void EditLocationChecks()
{
	auto& state = zbn::S();
	const auto saved = state;
	// Leave room for a nonzero position field in the simulated record.
	struct Window {
		uintptr_t prefix = 0;
		float x = 0, y = 0, w = 36, h = 36, rect[4] = {0, 0, 36, 36};
		uintptr_t item = 0;
		Window* parent = nullptr;
		Window* child = nullptr;
		Window* next = nullptr;
	} root, layer, tip, shelf, hidden, button;
	auto* tooltip = &tip;
	state.tooltipGlobal = reinterpret_cast<uintptr_t>(&tooltip);
	state.oWinParent = offsetof(Window, parent);
	state.oFirstChild = offsetof(Window, child);
	state.oNextSibling = offsetof(Window, next);
	state.oWinPos = offsetof(Window, x);
	state.oImgSize = offsetof(Window, w);
	state.oImgRect = offsetof(Window, rect);
	state.oItemRecord = offsetof(Window, item);
	root.child = &layer; layer.parent = &root; layer.child = &tip; tip.parent = &layer;
	layer.next = &shelf; shelf.parent = &root; shelf.child = &hidden; shelf.w = 140; shelf.h = 80;
	hidden.parent = &shelf; hidden.next = &button; hidden.rect[2] = 0;
	button.parent = &shelf; button.x = 64; button.y = 12;
	button.item = hidden.item = tip.item = 42;
	auto find = [] {return std::wstring(ControlPosition(42, 1200, 900));};
	Check(find() == L"at the top left", "Edit found at top left in a simulated shelf");
	shelf.x = 1000; shelf.y = 800;
	Check(find() == L"at the bottom right", "Edit follows a moved shelf without reloading");
	shelf.x = 0; shelf.y = 425;
	Check(find() == L"on the left", "Edit can move to a side shelf");
	shelf.x = 540; shelf.y = 810;
	Check(find() == L"at the bottom centre", "Edit position includes parent offsets");
	button.x = 146;
	Check(find().empty(), "a scrolled out button is not a visible copy");
	button.x = 64; shelf.rect[2] = 0;
	Check(find().empty(), "a hidden parent hides its children");
	shelf.rect[2] = 36; shelf.x = 1250;
	Check(find().empty(), "off-window shelves are ignored");
	shelf.x = 0; button.item = 11;
	Check(find().empty(), "hidden and popup copies do not count as a shelf");
	button.item = 42; button.parent = nullptr;
	Check(find().empty(), "detached palettes do not supply a location");
	button.parent = &shelf; state.oWinPos = 0;
	Check(find().empty(), "missing layout fields do not invent a position");
	state = saved;
}

static void PaletteRouteChecks()
{
	auto& state = zbn::S();
	const auto saved = state;
	struct Title { int prefix = 0; char name[128] = {}; };
	struct Item { uintptr_t prefix = 0; Title* title = nullptr; };
	struct Window {
		uintptr_t vt = 0;
		float x = 0, y = 0, w = 36, h = 36, rect[4] = {0, 0, 36, 36};
		Item* item = nullptr;
		Window* parent = nullptr;
		Window *child = nullptr, *next = nullptr;
		int count = 0;
		Window* list[2] = {};
	} root, layer, tip, bar, customTab, stockTab, stock, custom, group, copy, original, lookalike;
	Title clay{0, "My Clay"}, tools{0, "Tools"}, stockName{0, "Transform"}, other{0, "Edit"};
	Item clayName{0,&clay}, subName{0,&tools}, transform{0,&stockName}, edit{0,&other}, fake{0,&other};
	auto* tooltip = &tip;
	state.tooltipGlobal = reinterpret_cast<uintptr_t>(&tooltip);
	state.oWinParent = offsetof(Window, parent);
	state.oFirstChild = offsetof(Window, child);
	state.oNextSibling = offsetof(Window, next);
	state.oPaletteCount = offsetof(Window, count);
	state.oPaletteList = offsetof(Window, list);
	state.oWinPos = offsetof(Window, x);
	state.oImgSize = offsetof(Window, w);
	state.oImgRect = offsetof(Window, rect);
	state.oItemRecord = offsetof(Window, item);
	state.oItemTitle = offsetof(Item, title);
	state.cmdTextAt = offsetof(Title, name);
	auto* visibleStrip = &root;
	auto* paletteBar = &bar;
	state.menuBarGlobal = reinterpret_cast<uintptr_t>(&visibleStrip);
	state.popupMgrGlobal = reinterpret_cast<uintptr_t>(&paletteBar);
	Check(!zbn::IsPaletteBar(reinterpret_cast<uintptr_t>(visibleStrip)) && zbn::IsPaletteBar(reinterpret_cast<uintptr_t>(paletteBar)),
		"detached palettes belong to the native popup manager, not the visible strip");
	root.child = &bar; bar.parent = &root; bar.next = &layer;
	tip.parent = &layer; layer.parent = &root;
	bar.w = 1200; bar.h = 44; bar.child = &customTab;
	customTab.x = 920; customTab.parent = &bar; customTab.next = &stockTab; stockTab.parent = &bar;
	stock.item = stockTab.item = &transform; custom.item = customTab.item = &clayName;
	bar.count = 2; bar.list[0] = &stock; bar.list[1] = &custom;
	stock.child = &original; original.parent = &stock; original.item = &edit;
	custom.child = &group; group.parent = &custom; group.item = &subName;
	group.child = &lookalike; lookalike.parent = &group; lookalike.item = &fake;
	copy.item = &edit; copy.parent = &group;
	auto locate = [&] {return LocateControl(reinterpret_cast<uintptr_t>(&edit),1200,900,"Transform");};
	Check(locate().path == L"Transform", "another command named Edit is ignored");
	lookalike.next = &copy;
	Check(locate().path == L"My Clay > Tools" && std::wstring(locate().menu) == L"at the top right",
		"custom Edit copy wins with nested group and reordered tabs");
	stock.child = nullptr;
	Check(locate().path == L"My Clay > Tools", "custom-only menu route does not require the original palette");
	strcpy_s(clay.name, "My new menu");
	Check(locate().path == L"My new menu > Tools", "renamed custom menu is read on demand");
	customTab.rect[2] = 0;
	Check(locate().path.empty(), "no route is reported for a hidden menu");
	customTab.rect[2] = 36;
	group.child = nullptr;
	Check(locate().path.empty(), "a removed Edit control does not leave a stale route");
	group.child = &copy;
	state.oItemTitle = 0;
	Check(locate().path.empty(), "unavailable palette titles never generate a menu guess");
	state = saved;
}

static uintptr_t gProjectionFixtureItem = 0, gProjectionFixtureWindow = 0;
static const char* gProjectionFixturePath = nullptr;

static uintptr_t __fastcall FindProjectionFixtureWindow(const char* path)
{
	return gProjectionFixturePath && !strcmp(path, gProjectionFixturePath) ? gProjectionFixtureWindow : 0;
}

static char* __fastcall ReadProjectionFixturePath(uintptr_t item, uintptr_t window, char* out, char, uintptr_t)
{
	if (item == gProjectionFixtureItem && window == gProjectionFixtureWindow)
		strcpy_s(out, 512, gProjectionFixturePath);
	return out;
}

static void PerspectiveControlChecks()
{
	auto& state = zbn::S();
	const auto saved = state;
	struct Record { int reserved = 0; uint8_t flags = 0; } actual, unrelated;
	struct Window {
		uintptr_t vt = 0, item = 0, parent = 0;
		Window* child = nullptr;
		Window* next = nullptr;
	} root, tip, control, different;
	struct Table { uintptr_t reserved; uintptr_t persp; };
	Table table{reinterpret_cast<uintptr_t>(&unrelated), reinterpret_cast<uintptr_t>(&actual)};
	auto* tablePtr = &table;
	auto* tipPtr = &tip;
	uint32_t projection[5] = {};
	state.ok = true;
	state.projGlobal = reinterpret_cast<uintptr_t>(projection);
	state.uiGlobal = reinterpret_cast<uintptr_t>(&tablePtr);
	state.perspectiveItemAt = offsetof(Table, persp);
	state.oItemFlags = offsetof(Record, flags);
	state.tooltipGlobal = reinterpret_cast<uintptr_t>(&tipPtr);
	state.oWinParent = offsetof(Window, parent);
	state.oFirstChild = offsetof(Window, child);
	state.oNextSibling = offsetof(Window, next);
	state.oItemRecord = offsetof(Window, item);
	state.findItemFn = reinterpret_cast<uintptr_t>(&FindProjectionFixtureWindow);
	state.itemPathFn = reinterpret_cast<uintptr_t>(&ReadProjectionFixturePath);
	tip.parent = control.parent = different.parent = reinterpret_cast<uintptr_t>(&root);
	root.child = &different;
	different.next = &control;
	control.item = gProjectionFixtureItem = table.persp;
	different.item = table.reserved;
	gProjectionFixtureWindow = reinterpret_cast<uintptr_t>(&control);
	gProjectionFixturePath = "Studio:Camera:Lens Toggle";
	char path[256] = {};
	Check(zbn::PerspectivePath(path) && !strcmp(path, gProjectionFixturePath),
		"Perspective resolves a renamed command by the projection-linked record");
	gProjectionFixturePath = "Another Palette:Projection";
	Check(zbn::PerspectivePath(path) && !strcmp(path, gProjectionFixturePath),
		"Perspective invalidates a cached path when the UI changes");
	control.item = different.item;
	Check(!zbn::PerspectivePath(path) && !path[0], "Perspective rejects a path that no longer points at the verified record");
	control.item = table.persp;

	const OverlayState savedOverlay = gOverlay;
	const double savedAnchor = gAnchorScale;
	gOverlay = {};
	gOverlay.visible = true;
	gOverlay.docW = gOverlay.docH = 512;
	gAnchorScale = 100;
	char operation[] = "set", restore[] = "restore", probe[] = "probe 0.4", done[] = "done";
	projection[4] = 1;
	actual.flags = 1;
	Check(ProjectionState() == 1 && RSAutoFitFrame(probe, 0, nullptr, 0, nullptr, 0, nullptr) == 40,
		"Auto Fit can begin capture while Perspective is active");
	Check(RSVerifyPerspective(operation, 0, nullptr, 0, nullptr, 0, nullptr) == 0 &&
		gPerspectiveSetCheck < 0, "Perspective execution must actually change the projection");
	projection[4] = 0;
	actual.flags = 0;
	Check(ProjectionState() == 0 && RSVerifyPerspective(operation, 0, nullptr, 0, nullptr, 0, nullptr) == 1,
		"Auto Fit records the successful switch to a flat view");
	Check(RSVerifyPerspective(restore, 1, nullptr, 0, nullptr, 0, nullptr) == 0 &&
		gPerspectiveRestoreCheck < 0, "Perspective restoration reports a failed round trip");
	projection[4] = 1;
	actual.flags = 1;
	Check(RSVerifyPerspective(restore, 1, nullptr, 0, nullptr, 0, nullptr) == 1 && gPerspectiveRestoreCheck > 0,
		"Perspective restoration is verified against the projection and switch");
	state.projGlobal = 0;
	Check(ProjectionState() == -1 && RSAutoFitFrame(probe, 0, nullptr, 0, nullptr, 0, nullptr) == 40,
		"Auto Fit can begin capture when projection discovery is unavailable");
	RSAutoFitFrame(done, 0, nullptr, 0, nullptr, 0, nullptr);
	gOverlay = savedOverlay;
	gAnchorScale = savedAnchor;
	gProjectionFixtureItem = gProjectionFixtureWindow = 0;
	gProjectionFixturePath = nullptr;
	gPerspectiveSetCheck = gPerspectiveRestoreCheck = 0;
	state = saved;
}

static void PerspectiveNoticeChecks()
{
	Check(PerspectiveNotice("Auto Fit applied.", 'p', {L"on the left"}) ==
		L"Auto Fit applied.\nPerspective is on. To turn it off, choose Persp (P) on the left.",
		"Perspective warning keeps the fit result and locates a moved button");
	Check(PerspectiveNotice("", 256 | 'v', {L"", L"at the top right", L"My Tools > Camera"}) ==
		L"Perspective is on. To turn it off, choose My Tools at the top right > Camera > Persp (Shift+V).",
		"Perspective warning uses a verified custom submenu and remapped shortcut");
	Check(PerspectiveNotice(nullptr, 0, {}) == L"Perspective is on. To turn it off, choose Persp.",
		"Perspective warning does not guess the location or shortcut");
}

static void OverlayWaitChecks()
{
	Check(OverlayWaitNotice(116, {L"", L"at the top right", L"My Tools > Sculpt"}).find(L"My Tools at the top right > Sculpt > Edit (T)") != std::wstring::npos &&
		GuideEditHint(0, {L"", L"at the top left", L"Clay"}).find(L"Clay at the top left > Edit") != std::wstring::npos,
		"menu-only layouts use verified custom menu names with or without a shortcut");
	Check(ControlTarget(L"Edit", 0, {L"on the left", L"at the top right", L"Clay"}) == L"Edit on the left",
		"visible Edit takes priority over a menu copy");
	Check(ControlLabel(L"Edit", 116) == L"Edit (T)", "Edit shows the factory binding when assigned");
	Check(OverlayWaitNotice(256 | 'v', {L"on the right"}).ends_with(L"choose Edit (Shift+V) on the right.") &&
		GuideEditHint(256 | 'v', {L"on the right"}).find(L"Edit (Shift+V) on the right") != std::wstring::npos,
		"wait notice and Guide use the same remapped Edit shortcut");
	Check(GuideEditHint(512 | 1024 | 'e', {}).find(L"Edit (Ctrl+Alt+E)") != std::wstring::npos &&
		OverlayWaitNotice('7', {}).ends_with(L"choose Edit (7)."), "a second binding is read without a restart");
	Check(ControlLabel(L"Edit", 80) == L"Edit (F1)" && ControlLabel(L"Edit", 256 | 253) == L"Edit (Shift+Up)" &&
		ControlLabel(L"Edit", 512 | 9) == L"Edit (Ctrl+Tab)", "ZBrush special keys display as names");
	const UINT symbol = MapVirtualKeyW(VK_OEM_1, MAPVK_VK_TO_CHAR) & 0xffff;
	if (symbol > 32 && symbol != 127)
		Check(ControlLabel(L"Edit", VK_OEM_1) == std::wstring(L"Edit (") + static_cast<wchar_t>(symbol) + L")",
			"Edit punctuation follows the keyboard layout");
	for (double missing : {0., -1., 256., 1., 1.5, 5447796.})
		Check(OverlayWaitNotice(missing, {}).ends_with(L"choose Edit.") &&
			GuideEditHint(missing, {L"on the left"}).find(L"Edit on the left") != std::wstring::npos,
			"no invented key for unbound or unsupported Edit shortcuts");
	auto state = [](const char* name) {
		char key[32];
		strcpy_s(key,name);
		return RSIsOn(key,0,nullptr,0,nullptr,0,nullptr)==1;
	};
	auto arm = [] { RSOverlayWait(nullptr,0,nullptr,0,nullptr,0,nullptr); };
	auto stop = [] { RSOverlayStop(nullptr,0,nullptr,0,nullptr,0,nullptr); };
	stop();
	Check(!state("overlay") && state("overlayoff") && !state("overlayactive"), "Overlay starts off");
	arm();
	Check(state("overlay") && !state("overlayoff") && !state("overlayactive") && !gOverlay.visible,
		"Overlay stays lit without rendering while waiting for Edit");
	bool blocked = true;
	for(int i=2;i<kHotkeyCount;i++) blocked &= !OverlayAllowsKey(i);
	Check(OverlayAllowsKey(0) && OverlayAllowsKey(1) && blocked,"only Overlay and Overlay Off shortcuts work while waiting");
	Check(!OverlayReady(true,0,1) && !OverlayReady(true,0,1) && !OverlayReady(true,-1,1) && !OverlayReady(true,-1,1),
		"Edit off or unreadable cannot activate the overlay");
	Check(!OverlayReady(true,1,1) && !OverlayReady(false,1,1) && !OverlayReady(true,1,1),
		"a dialog or stroke interrupts the Edit readiness check");
	Check(!OverlayReady(true,1,2) && OverlayReady(true,1,2),"Edit must settle on the same project before dispatch");
	stop();
	Check(!OverlayReady(true,1,2) && !OverlayReady(true,1,2) && state("overlayoff"),
		"Overlay Off cancels even with a timer message queued");
	arm();
	OverlayReady(true,1,3);
	stop();
	arm();
	Check(!OverlayReady(true,1,3) && OverlayReady(true,1,3),"rearming starts with a fresh Edit check");
	stop();
	gOverlay.visible = true;
	Check(state("overlay") && !state("overlayoff") && state("overlayactive") && OverlayAllowsKey(kAddCurrentHotkey),
		"active Overlay exposes controls and permits reference shortcuts");
	gOverlay.visible = false;
}

// Exercise the same hit testing, preview, release and project settings as
// the mouse hook, without installing hooks or moving the user's pointer.
static void PanelResizeChecks()
{
	const auto originalDir = gProjectDir;
	gProjectDir = jefstore::Projects() + L"resize-test\\";
	fs::create_directories(gProjectDir);
	const std::string legacy = "1 0 1 0 3 48 0 3 4 1 1 100 100 75 0 200 0 0 1 3";
	Put(DisplayPath(),legacy);
	gPureRefWidth = 4900;
	gDisplayLoaded = false;
	LoadDisplay();
	Check(gPureRefWidth==3500 && gLastSnapped==3, "older project uses the original 35 percent panel");
	gOverlay.visible = true;
	gOverlay.docW = 800; gOverlay.docH = 600; gOverlay.pixelsPerDoc = 1.5;
	gOverlay.screenX = -1000; gOverlay.screenY = 50;
	gCanvasDocX0 = -100; gCanvasDocX1 = 900; gCanvasDocY0 = -20; gCanvasDocY1 = 780;
	gKeyLiveW = 1200; gKeyLiveH = 900; gKeyLive.assign(1200*900,255);
	int x,y,w,h;
	for (int left : {0,1}) {
		gPanelLeft = left;
		gMulti = !left;
		gPureRefWidth = 3500;
		PanelRect(1200,900,x,y,w,h);
		const int edge = left ? x+w : x;
		const LONG start = edge-1000+(left ? -4 : 3);
		const int direction = left ? 1 : -1;
		const POINT down = {start,400};
		PanelResize hit = {};
		Check(w==350 && h==800 && x==(left ? -100 : 550) && PanelResizeHit(down,hit),
			left ? "left single-view divider on a scaled monitor" : "right multiview divider on a scaled monitor");
		Check(!PanelResizeHit({start,29},hit) && !PanelResizeHit({start,830},hit) &&
			!PanelResizeHit({edge-1000+direction,400},hit) && !PanelResizeHit({edge-1000-direction*10,230},hit),
			"border excludes the sculpt, arrows and points outside the canvas");
		auto& key = gKeyLive[350*1200+start+1000];
		key = 128;
		Check(!PanelResizeHit(down,hit),"menu over divider keeps its click");
		key = 255;
		PanelResizeHit(down,gPanelResize);
		const auto prior = Read(DisplayPath());
		gPanelPreview = gPureRefWidth.load();
		UpdatePanelResize(start+direction*120,false,false);
		PanelRect(1200,900,x,y,w,h);
		const auto toolbar = PureRefToolbar(x,y,w,h).bounds;
		Check(w==470 && (left ? x==-100 : x+w==900) && toolbar.left+toolbar.right==2*x+w &&
			Read(DisplayPath())==prior && gPureRefWidth==3500,"dragging resizes live around the fixed outer edge without saving");
		Check(DragPanelWidth(gPanelResize,start+direction*4000)==7000 && DragPanelWidth(gPanelResize,start-direction*4000)==2320,
			"extreme drag preserves space for controls and model");
		UpdatePanelResize(start+direction*100,true,false);
		gPureRefWidth = 3500;
		gDisplayLoaded = false;
		LoadDisplay();
		Check(gPureRefWidth==4500 && !gPanelPreview && gPanelLeft==left && gMulti==!left && gLastSnapped==3,
			"release position persists with the project's other display settings");
		gPanelPreview = 5000;
		++gReferenceProjectRevision;
		Check(UpdatePanelResize(start+direction*200,true,false) && !gPanelPreview && gPureRefWidth==4500,
			"project change cancels the previous preview");
	}
	gCanvasDocX1 = 1500;
	PanelRect(1200,900,x,y,w,h);
	Check(w==720 && x==-100, "window resize preserves the chosen proportion");
	gMode = 2;
	PanelRect(1200,900,x,y,w,h);
	Check(w==560 && !PanelResizeHit({-544,400},gPanelResize),"Board retains its original width and input");
	gMode = 0;
	Check(!PanelResizeHit({-544,400},gPanelResize),"Classic ignores divider drags");
	gMode = 1;
	gCanvasDocX0 = -600; gCanvasDocX1 = 400;
	PanelResize hit = {};
	const POINT offDoc = {-1153,400};
	Check(PanelResizeHit(offDoc,hit), "inner edge remains draggable beyond the document");
	gLiveCovers = {{-200,300,-100,400}};
	Check(!PanelResizeHit(offDoc,hit), "off-document menu blocks divider input");
	gLiveCovers.clear();
	for (int left : {0,1}) {
		gPanelLeft = left;
		gMulti = !left;
		gPureRefWidth = left ? 2500 : 5800;
		SaveDisplay();
		char zoom[] = "zoomout 200", reset[] = "3";
		RSDisplay(zoom,0,nullptr,0,nullptr,0,nullptr);
		Check(gPureRefWidth==(left ? 2500 : 5800), "changing zoom alone preserves panel width");
		gPanelPreview = 6000;
		gRedrawPending = false;
		const float ok = RSAdjust(reset,0,nullptr,0,nullptr,0,nullptr);
		PanelRect(1200,900,x,y,w,h);
		Check(ok==1 && gRedrawPending && !gPanelPreview && w==350 && x==(left ? -600 : 50) &&
			!UpdatePanelResize(700,true,false), "Reset restores 35 percent and ignores a late drag release");
		gPureRefWidth = 4900;
		gDisplayLoaded = false;
		LoadDisplay();
		Check(gPureRefWidth==kDefaultPanelWidth && gPanelLeft==left && gMulti==!left,
			"Reset saves default width without changing side or Multiview");
	}
	gProjectDir = originalDir;
	gDisplayLoaded = false;
	LoadDisplay();
	Check(gPureRefWidth==3500, "a project without saved width does not inherit the previous panel");
	gOverlay = {};
	gKeyLive.clear();
	gKeyLiveW = gKeyLiveH = 0;
	gCanvasDocX0 = gCanvasDocX1 = gCanvasDocY0 = gCanvasDocY1 = 0;
}

int wmain(int argc, wchar_t** argv)
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc != 2 && argc != 3) return 2;
	const std::wstring base = jefstore::Dir(fs::absolute(argv[1]).native());
	if (argc == 2 && !fs::create_directory(base)) return 2;
	if (argc == 3 && wcscmp(argv[2], L"--reopen")) return 2;
	const std::wstring home = base + L"home\\Jef\\", local = base + L"local\\Jef\\", old = base + L"old\\";
	gTesting = true;
	gDataFolder = home;
	if (argc == 3) {
		const auto pending = jefstore::Settings()+L"restart.txt";
		Check(jefstore::State().offline && Read(jefstore::ReadPath(pending))=="waiting for H",
			"fresh process finds queued local edits");
		jefstore::CheckStorage();
		Check(!jefstore::State().offline && Read(jefstore::Settings()+L"restart.txt")=="waiting for H",
			"fresh process completes automatic recovery");
		const auto transferred = base + L"fresh PC\\OneDrive\\received.zpr";
		Reopen(transferred);
		Check(!gProjectDir.empty() && gBoard.size() == 1 && gBoard[0].x == 15 &&
			Read(ResolveImage(gBoard[0].path)) == "photo" && Read(ResolveImage(gViews[0].path)) == "pixels",
			"fresh process restores the transferred ZPR, board and photos using only shared storage");
		Check(std::distance(fs::directory_iterator(fs::path(transferred).parent_path()), fs::directory_iterator{}) == 1,
			"no extra files created in the synced folder");
		return failures != 0;
	}
	const std::wstring blocked = base + L"blocked";
	Put(blocked, "read only");
	Check(jefstore::Select(home, local, old) == home && !fs::exists(local), "writable home wins");
	Check(jefstore::Select(blocked + L"\\Jef\\", local, old) == local, "unavailable home falls back locally");
	Put(base + L"bad\\Boards", "blocked");
	Check(jefstore::Select(base + L"bad\\", local, old) == local, "unusable Boards forces the entire local root");
	const auto settings = jefstore::Settings(), boards = jefstore::Boards();
	Put(old + L"hotkeys.txt", "343 325\n");
	Put(old + L"display.txt", "legacy");
	Put(old + L"nav_log.txt", "leave local");
	Put(old + L"source.txt", "leave local");
	Put(settings + L"display.txt", "newer");
	jefstore::Seed(home, {old});
	Check(Read(HotkeyFile()) == "343 325\n" && Read(settings + L"display.txt") == "newer", "seed missing settings only");
	Check(!fs::exists(settings + L"source.txt") && !fs::exists(settings + L"nav_log.txt"), "no installer or log migration");
	Check(BoardPath() == settings + L"board.txt" && LastBoardPath() == settings + L"last_board.txt" &&
		ConfigPath() == settings + L"reference_path.txt", "one settings location");
	const std::wstring legacy = old + L"JRef\\";
	const std::string view = "1 0 0 0 1 0 0 1 1 0 0 -1 0|References\\Front\\portrait.png\n";
	Put(legacy + L"project.jref", view);
	Put(legacy + L"References\\Front\\portrait.png", "pixels");
	Put(legacy + L"view0_ref1_subject.bin", "mask");
	Put(legacy + L"view0_shape.bin", "shape");
	Put(legacy + L"anchor.txt", "anchor");
	Put(legacy + L"private.txt", "unrelated");
	Put(settings + L"last_project.txt", Utf8(legacy));
	const auto project = ProjectFolder();
	const auto manifest = Read(ViewsPath());
	const auto ref = manifest.substr(manifest.find('|')+1, manifest.find('\n')-manifest.find('|')-1);
	Check(jefstore::Under(project, jefstore::Projects()) && ref.starts_with("@Jef\\") &&
		Read(ResolveImage(ref)) == "pixels" &&
		Read(AnchorPath()) == "anchor" && Read(project + L"view0_ref1_subject.bin") == "mask" &&
		Read(project + L"view0_shape.bin") == "shape", "legacy project, references, masks and alignment copied");
	Check(!fs::exists(project + L"private.txt") && Read(legacy + L"project.jref") == view &&
		jefstore::Expand(Widen(Read(settings + L"last_project.txt").c_str())) == project, "source unchanged, remembered path updated");
	Put(project + L"display.txt", "changed");
	Check(jefstore::ImportProject(old + L"other\\..\\JRef\\") == project && Read(project + L"display.txt") == "changed",
		"relative link finds managed project without overwriting edits");
	const auto a = base + L"first\\sculpt.zpr", b = base + L"second\\sculpt.zpr";
	fs::create_directories(fs::path(a).parent_path());
	fs::create_directories(fs::path(b).parent_path());
	Check(jefstore::NewProject(a) != jefstore::NewProject(a), "two unlinked sculpts never inherit each other's references");
	const auto img = old + L"board photo.png", original = old + L"sample.jefboard";
	Put(img, "photo");
	Put(a, "test project a"); Put(b, "test project b");
	const std::string layout = "pan 4 5 1\n1 2 0.5 320 440 " + Utf8(img) + "\n";
	Put(original, layout);
	BoardOpen(original);
	const auto managed = BoardFile();
	Check(jefstore::Under(managed, boards) && Read(original) == layout && gBoard.size()==1 &&
		jefstore::Under(ResolveImage(gBoard[0].path), jefstore::Images()) && Read(ResolveImage(gBoard[0].path)) == "photo",
		"legacy board and image have managed copies");
	if (gBoard.empty()) return 1;
	gBoard[0].x = 15;
	Check(SaveBoardTo(managed), "save imported board");
	BoardOpen(original);
	Check(gBoard.size()==1 && gBoard[0].x == 15 && Read(original) == layout, "reopen managed edits, original stays unchanged");
	const auto first = SaveBoardWith(a);
	gBoard[0].x = 42;
	const auto second = SaveBoardWith(b);
	Check(!first.empty() && !second.empty() && first!=second && Read(first)!=Read(second) &&
		jefstore::Under(first, boards) && jefstore::Under(second, boards), "same filename in two folders keeps distinct snapshots");
	WaitForIndex();
	jefindex::Record ra, rb;
	Check(jefindex::Known(a, jefindex::Stamp(a), ra) && ra.board == first && ra.project == project &&
		jefindex::Known(b, jefindex::Stamp(b), rb) && rb.board == second && rb.project == project &&
		ra.hash != rb.hash && !fs::exists(LinkFor(a)) && !fs::exists(LinkFor(b)), "registry round trip without sidecars");
	const auto quick = base + L"QuickSave\\QS_001.zpr";
	fs::create_directories(fs::path(quick).parent_path());
	Put(quick,"quick");
	Check(IsQuickSave(quick) && jefstore::Under(SaveBoardWith(quick), boards) && !fs::exists(base+L"QuickSave\\QS_001.jefboard"),
		"QuickSave board stays in the shared library");
	const auto keep = Read(first);
	Check(!SaveBoardTo(first,false,false) && Read(first) == keep, "Save As never replaces existing board");
	HANDLE lock = CreateFileW(first.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
	Check(lock != INVALID_HANDLE_VALUE && !SaveBoardTo(first) && Read(first) == keep, "failed replacement preserves last save");
	CloseHandle(lock);
	gBoard.clear();
	SaveBoardWith(a);
	WaitForIndex();
	Check(jefindex::Known(a, jefindex::Stamp(a), ra) && ra.board.empty() && Read(first)==keep, "empty board clears association without deleting the snapshot");
	Check(GetFileAttributesW((old + L"board.txt").c_str()) == INVALID_FILE_ATTRIBUTES, "no working settings in old folder");
	const auto offline = base + L"offline.zpr";
	const std::string missing = "Jef link\n\n" + Utf8(base) + "disconnected\\Projects\\A\\\nboard\n\n" + Utf8(base) + "disconnected\\Boards\\B.jefboard\n";
	Put(offline, "offline");
	Put(LinkFor(offline), missing);
	gProjectDir.clear();
	SaveBoardWith(offline);
	Check(Read(LinkFor(offline)) == missing, "saving offline preserves unreachable project and board links");
	Put(LinkFor(offline), "Jef link\n\n" + Utf8(legacy) + "\n");
	fs::rename(legacy, old + L"moved");
	Check(ReadLink(LinkFor(offline)) == project, "migrated project survives removal of old folder");
	Put(boards + L"sample_02.jefboard", "existing");
	BoardFileIs(managed);
	Check(BoardNextName() == boards + L"sample_03.jefboard", "Save As finds next unused name in Boards");
	WaitForIndex();
	const auto alias = old + L"renamed.jpg";
	Put(alias,"photo");
	const auto boardRef = jefstore::BoardImage(img);
	const auto slot0 = ProjectImage(0, alias), slot3 = ProjectImage(3, alias);
	const auto embedded = jefstore::EmbeddedImage(L"PureRef.png", {'p','h','o','t','o'});
	Check(ResolveImage(slot0) == jefstore::ImagePath(boardRef) && ResolveImage(slot3) == ResolveImage(slot0) &&
		jefstore::ImagePath(embedded) == ResolveImage(slot0) && slot0.ends_with("renamed.jpg"),
		"board, two views and embedded PureRef use the same bytes with original labels");
	Check(std::distance(fs::directory_iterator(jefstore::Images()), fs::directory_iterator{}) == 2,
		"two unique images occupy exactly two library files");
	const auto oldTime = fs::last_write_time(alias);
	Put(alias, "PHOTO"); fs::last_write_time(alias,oldTime);
	Check(ResolveImage(ProjectImage(1,alias)) != ResolveImage(slot0) && Read(ResolveImage(slot0))=="photo",
		"same-size image with unchanged timestamp and different bytes gets a new identity");
	Put(alias,"abc");
	Check(jefstore::HashFile(alias)==L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
		"known SHA-256 vector");
	std::vector<unsigned char> bmp(58,0);
	bmp[0]='B'; bmp[1]='M'; bmp[2]=58; bmp[10]=54; bmp[14]=40; bmp[18]=bmp[22]=bmp[26]=1; bmp[28]=24; bmp[56]=255;
	auto libraryImage = jefstore::ImagePath(jefstore::EmbeddedImage(L"red.bmp", bmp));
	std::vector<uint32_t> pixels;
	auto decoded = OpenBitmap(libraryImage,pixels);
	Check(decoded && decoded->GetWidth()==1 && decoded->GetHeight()==1, "real bitmap decodes from shared library");
	Check(jefstore::ImagePath(L"@Jef\\..\\test.png").empty(), "invalid digest cannot escape image library");
	const auto cloud = base + L"OneDrive - Uni\\renamed.zpr";
	Put(cloud, Read(b));
	Reopen(cloud);
	Check(gProjectDir==project && gBoard.size()==1 && gBoard[0].x==42 && BoardFile()!=second &&
		!fs::exists(LinkFor(cloud)), "copy across directories restores references and private board by content");
	Check(jefindex::Known(cloud, jefindex::Stamp(cloud), ra) && ra.hash==rb.hash &&
		ra.board!=second && Read(ra.board)==Read(second), "copied project gets its own registry path");
	const auto renamed = base + L"renamed twice.zpr";
	fs::rename(cloud,renamed);
	Reopen(renamed);
	Check(gProjectDir==project && gBoard.size()==1 && gBoard[0].x==42, "rename with no original file");
	const auto increment = base + L"sculpt_003.zpr";
	Put(increment,"new sculpt content after working"); ZprDone(increment,true); WaitForIndex();
	Check(jefindex::Known(increment,jefindex::Stamp(increment),ra) && ra.hash!=rb.hash && ra.project==project &&
		!ra.board.empty() && ra.board!=second && !fs::exists(LinkFor(increment)), "observed incremental save keeps references and snapshots its board");
	const auto unknown = base + L"unrelated\\sculpt.zpr";
	Put(unknown,"test project c"); Reopen(unknown);
	Check(gProjectDir.empty() && gBoard.empty(), "same filename and size with different bytes stays blank");
	Reopen(increment);
	Check(gProjectDir==project && gBoard.size()==1, "known path restores immediately");
	Put(increment,"unrelated replacement with new bytes"); Reopen(increment);
	Check(gProjectDir.empty() && gBoard.empty(), "overwritten path cannot inherit unrelated data");
	const auto late = base + L"late.zpr";
	Put(late, Read(b));
	ZprDone(late,false); WaitForIndex();
	ZprDone(unknown,false); WaitForIndex(); ApplyProjectMatches();
	Check(gProjectDir.empty() && gBoard.empty(), "late match cannot switch the user's next project");
	ZprDone(late,false); WaitForIndex(); BoardOpen(managed); ApplyProjectMatches();
	Check(BoardFile()==managed, "late match cannot replace a manually opened board");
	const auto pre = base + L"legacy.zpr";
	Put(pre,"historical sculpt");
	const auto historical = "Jef link\n\n"+Utf8(project)+"\nboard\n\n"+Utf8(original)+"\n";
	Put(LinkFor(pre),historical);
	Reopen(pre);
	Check(gProjectDir==project && BoardFile()==managed && Read(LinkFor(pre))==historical &&
		jefindex::Known(pre,jefindex::Stamp(pre),ra) && !ra.hash.empty(), "legacy link is read once, registered, and left intact");
	const auto xfer = base + L"new computer\\just the sculpt.zpr";
	Put(xfer,Read(pre)); Reopen(xfer);
	Check(gProjectDir==project && gBoard.size()==1 && gBoard[0].x==15 && !fs::exists(LinkFor(xfer)),
		"migrated project travels as one .zpr");
	const auto large = base + L"large.zpr";
	Put(large, std::string(5*1024*1024+7,'A'));
	ZprDone(large, true); WaitForIndex();
	const auto other = base + L"other.zpr";
	auto changed = Read(large); changed[2*1024*1024]='B'; Put(other,changed); Reopen(other);
	Check(gProjectDir.empty() && gBoard.empty(), "full streaming hash distinguishes a change in the middle of a multi-chunk file");
	WaitForIndex();

	const auto preserved = base + L"saved before overwrite.zpr";
	Put(preserved,Read(large));
	Reopen(large);
	if (gBoard.empty()) return 1;
	gBoard[0].x = 500;
	Put(large,"replaced with a newer sculpt");
	ZprDone(large,true); WaitForIndex();
	Reopen(preserved);
	Check(gBoard.size()==1 && gBoard[0].x==15, "older duplicate retains the correct board after the original is overwritten");
	const auto same = base + L"same.zpr";
	Put(same, Read(b)); Reopen(same);
	const auto stamp = fs::last_write_time(same);
	Sleep(15);
	Put(same,"test project z"); fs::last_write_time(same,stamp);
	Reopen(same);
	Check(gBoard.empty() && gProjectDir.empty(), "same path, size and modification time with replaced content does not reuse the old match");
	const auto single = base + L"fresh PC\\OneDrive\\received.zpr";
	Put(single,Read(pre));
	fs::rename(pre,base+L"original moved.zpr");
	WaitForIndex();
	EditLocationChecks();
	PaletteRouteChecks();
	OverlayWaitChecks();
	PerspectiveNoticeChecks();
	PerspectiveControlChecks();
	PanelResizeChecks();
	RecoveryChecks(base);
	printf("%d failures\n", failures);
	return failures != 0;
}
