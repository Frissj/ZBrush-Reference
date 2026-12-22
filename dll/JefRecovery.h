#pragma once
// Included inside jefstore. Only Jef-managed data is redirected. Explicit
// exports, source images and the user's .zpr always keep their own paths.
static constexpr uint64_t LowSpace = 10ull * 1024 * 1024;
struct Pending {
	Path rel, base;
	bool erased = false;
	uint64_t generation = 0;
};
struct Storage {
	Path primary, local;
	std::atomic<bool> offline{false}, reachable{true}, polling{false};
	std::mutex mutex;
	std::map<Path, Pending> pending;
	std::map<Path, Path> observed;
	uint64_t serial = 0, nextCheck = 0;
	bool low = false, failed = false, warnedLocal = false;
	std::string notice;
	// The native regression suite can simulate a Windows quota and a
	// disconnected volume without filling, mapping or changing any drive.
	bool (*testSpace)(const Path&, uint64_t&) = nullptr;
};
static Storage& State() { static auto* state = new Storage; return *state; }
static bool Available(const Path& root, uint64_t& bytes)
{
	if (root.empty()) return false;
	if (gTesting && State().testSpace) return State().testSpace(root, bytes);
	ULARGE_INTEGER caller = {};
	// First output honours the signed-in user's quota, even on a network share.
	if (!GetDiskFreeSpaceExW(root.c_str(), &caller, nullptr, nullptr)) return false;
	bytes = caller.QuadPart;
	return true;
}
static void CheckLow(uint64_t bytes)
{
	auto& s = State();
	std::lock_guard lock(s.mutex);
	if (bytes <= LowSpace && !s.low && !s.offline && s.notice.empty())
		s.notice = "Jef: H: has 10 MB or less available. Free up space soon.";
	s.low = bytes <= LowSpace;
}
static std::string TakeNotice()
{
	auto& s = State();
	std::lock_guard lock(s.mutex);
	std::string msg;
	msg.swap(s.notice);
	return msg;
}
static void Failed()
{
	auto& s = State();
	std::lock_guard lock(s.mutex);
	if (!s.failed) s.notice = "Jef could not save your changes. Check free space and write access in\n" + Utf8(s.local);
	s.failed = true;
}
static void Fallback(bool connected)
{
	auto& s = State();
	std::lock_guard lock(s.mutex);
	s.reachable = connected;
	s.offline = true;
	if (!s.warnedLocal) {
		s.notice = !connected ? "Jef: H: is unavailable." :
			s.low ? "Jef: H: has 10 MB or less available." : "Jef: H: could not accept the save.";
		s.notice += "\nSaving locally in " + Utf8(s.local) + "\nJef will retry H: automatically.";
		s.warnedLocal = true;
	}
}

static Path Relative(const Path& path)
{
	auto& s = State();
	for (const auto* root : {&s.primary, &s.local}) {
		if (root->empty() || _wcsnicmp(path.c_str(), root->c_str(), root->size())) continue;
		const Path normal = fs::path(path).lexically_normal().native();
		if (_wcsnicmp(normal.c_str(), root->c_str(), root->size())) return {};
		const Path rel = normal.substr(root->size());
		for (const wchar_t* child : {L"Settings\\",L"Boards\\",L"Images\\",L"Projects\\",L"Registry\\"})
			if (!_wcsnicmp(rel.c_str(), child, wcslen(child))) return rel;
	}
	return {};
}
static Path Marker(const Path& rel) { return State().local + L"Pending\\" + Key(rel) + L".txt"; }
static Path CurrentRoot()
{
	auto& s = State();
	return s.offline.load() ? s.local : s.primary;
}
static Path Rebase(const Path& p)
{
	const auto rel = Relative(p);
	return rel.empty() ? p : CurrentRoot() + rel;
}
static Path Portable(const Path& p)
{
	const auto rel = Relative(p);
	return rel.empty() ? p : L"@\\" + rel;
}
static Path Expand(const Path& p)
{
	if (!p.starts_with(L"@\\")) return Rebase(p);
	const auto full = CurrentRoot() + p.substr(2);
	return Relative(full).empty() ? Path() : full;
}
static Path Fingerprint(const Path& path, LONGLONG* modified = nullptr)
{
	// A missing file and an inaccessible one must never be treated alike.
	HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) {
		const DWORD e = GetLastError();
		return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? L"-" : L"?";
	}
	FILE_BASIC_INFO basic = {};
	BY_HANDLE_FILE_INFORMATION a = {};
	const bool ok = GetFileInformationByHandle(h, &a) && GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic);
	CloseHandle(h);
	if (!ok) return L"?";
	if (modified) *modified = basic.LastWriteTime.QuadPart;
	wchar_t buf[128] = {};
	swprintf_s(buf, L"%08lx%08lx-%08lx%08lx-%08lx%08lx-%016llx", a.nFileIndexHigh, a.nFileIndexLow,
		a.nFileSizeHigh, a.nFileSizeLow, a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime,
		static_cast<unsigned long long>(basic.ChangeTime.QuadPart));
	return buf;
}
static void Observe(const Path& path, const Path& rel)
{
	auto& s = State();
	if (rel.empty() || s.offline || rel.starts_with(L"Images\\")) return;
	const auto stamp = Fingerprint(path);
	if (stamp == L"?") return;
	std::lock_guard lock(s.mutex);
	if (!s.offline) s.observed[rel] = stamp;
}
static Path ReadPath(const Path& path)
{
	auto& s = State();
	const auto rel = Relative(path);
	if (rel.empty()) return path;
	{
		std::lock_guard lock(s.mutex);
		auto it = s.pending.find(rel);
		if (it != s.pending.end()) return it->second.erased ? Path() : s.local + rel;
	}
	if (!s.offline) return s.primary + rel;
	if (s.reachable && GetFileAttributesW((s.primary + rel).c_str()) != INVALID_FILE_ATTRIBUTES) return s.primary + rel;
	return s.local + rel;
}
static FILE* OpenRead(const Path& path, const wchar_t* mode = L"rb")
{
	const Path p = ReadPath(path);
	if (p.empty()) return nullptr;
	Observe(p, Relative(path));
	return _wfopen(p.c_str(), mode);
}
static bool File(const Path& path) { return RawFile(ReadPath(path)); }

template<class Write> static bool Atomic(const Path& path, Write write, bool replace)
{
	const auto parent = fs::path(path).parent_path().native();
	wchar_t tmp[MAX_PATH] = {};
	if (!GetTempFileNameW(parent.c_str(), L"jef", 0, tmp)) return false;
	FILE* f = _wfopen(tmp, L"wb");
	if (f) {
		SetLastError(ERROR_SUCCESS);
		bool good = true;
		if constexpr (std::is_same_v<decltype(write(f)),bool>) good = write(f);
		else write(f);
		good = good && !ferror(f);
		if (!fclose(f) && good && MoveFileExW(tmp, path.c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0)) return true;
	}
	const DWORD error = GetLastError();
	DeleteFileW(tmp);
	SetLastError(error);
	return false;
}
static bool SaveMarker(const Pending& p)
{
	return Atomic(Marker(p.rel), [&](FILE* f) {
		fprintf(f, "Jef pending 1\n%s\n%s\n%d\n", Utf8(p.rel).c_str(), Utf8(p.base).c_str(), p.erased ? 1 : 0);
	}, true);
}
static void LoadPending()
{
	auto& s = State();
	WIN32_FIND_DATAW data = {};
	const Path dir = s.local + L"Pending\\";
	HANDLE h = FindFirstFileW((dir + L"*.txt").c_str(), &data);
	if (h == INVALID_HANDLE_VALUE) return;
	do {
		const Path path = dir + data.cFileName;
		if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
		FILE* f = _wfopen(path.c_str(), L"rb");
		if (!f) continue;
		char row[4][2048] = {};
		for (auto& line : row) if (fgets(line, sizeof line, f)) line[strcspn(line,"\r\n")] = 0;
		fclose(f);
		Pending p{Widen(row[1]), Widen(row[2]), !strcmp(row[3], "1"), ++s.serial};
		if (!strcmp(row[0],"Jef pending 1") && !p.rel.empty() && Relative(s.local + p.rel) == p.rel &&
			p.rel.find(L':') == Path::npos && Marker(p.rel) == path && (p.erased || RawFile(s.local + p.rel)))
			s.pending[p.rel] = p;
	} while (FindNextFileW(h, &data));
	FindClose(h);
}
static void InitializeStorage()
{
	auto& s = State();
	if (gTesting) {
		s.primary = gDataFolder;
		s.local = Dir(gDataFolder + L"..\\Fallback");
		Prepare(s.primary);
	} else {
		s.primary = L"H:\\Jef\\";
		s.local = EnvHome(L"LOCALAPPDATA");
		if (!Prepare(s.local)) { s.local = DataFolder() + L"Jef\\"; Prepare(s.local); }
	}
	const bool ready = Prepare(s.primary);
	s.offline = !ready;
	s.reachable = ready;
	LoadPending();
	if (!s.pending.empty()) s.offline = true;
	if (!gTesting) {
		const Path dll = DllFolder();
		const Path root = CurrentRoot();
		Seed(root, {root == s.local ? Path() : s.local + L"Settings\\", EnvHome(L"APPDATA"),
			DataFolder(), dll, InstallSource(dll), root + L"Jef_Data\\", L"C:\\Users\\Public\\Documents\\Jef\\"});
	}
	uint64_t bytes = 0;
	if (Available(s.primary, bytes)) {
		CheckLow(bytes);
		if (!ready && bytes <= LowSpace) Fallback(true);
	}
	if (!ready && !gTesting && !s.warnedLocal && (GetDriveTypeW(L"H:\\") != DRIVE_NO_ROOT_DIR || RawFile(s.local + L"had-home.txt")))
		Fallback(false);
	if (ready && !gTesting && !RawFile(s.local + L"had-home.txt"))
		Atomic(s.local + L"had-home.txt", [](FILE* f) { fputs("H:",f); }, false);
}
static Path Home()
{
	static const bool initialized = [] { InitializeStorage(); return true; }();
	return CurrentRoot();
}

static bool Enough(const Path& root, uint64_t need, bool& connected)
{
	uint64_t free = 0;
	connected = Available(root, free);
	if (connected && root == State().primary) CheckLow(free);
	return connected && free >= need;
}
static bool ProtectedError(DWORD e)
{
	return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION || e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS;
}

// The marker and local copy survive a restart. Subsequent edits retain the
// original H: baseline, even after a second failed recovery attempt.
template<class Write> static bool Stage(const Path& rel, Write write, bool replace, uint64_t need, bool erase)
{
	auto& s = State();
	const Path dest = s.local + rel;
	bool connected;
	if (!Make(fs::path(dest).parent_path().native()) || !Make(s.local + L"Pending\\") ||
		!Enough(s.local, need + 1024, connected)) { Failed(); return false; }
	std::unique_lock lock(s.mutex);
	const auto previous = s.pending.find(rel);
	const Path base = previous != s.pending.end() ? previous->second.base :
		s.observed.count(rel) ? s.observed.at(rel) : L"?";
	Pending p{rel,base,erase,++s.serial};
	if (!replace && RawFile(dest)) return false;
	if (!erase && !Atomic(dest, write, replace)) { lock.unlock(); Failed(); return false; }
	const bool marked = SaveMarker(p);
	s.pending[rel] = p;
	s.offline = true;
	if (!marked) s.notice = "Jef saved locally but could not queue automatic recovery.\n" + Utf8(dest);
	else s.failed = false;
	return true;
}

template<class Write> static bool WriteFileSafe(const Path& path, Write write, bool replace = true, uint64_t need = 4096)
{
	auto& s = State();
	const Path rel = Relative(path);
	if (rel.empty()) return Atomic(path, write, replace);
	if (!replace && File(path)) return false;
	if (!s.offline) {
		bool connected = false;
		const Path dest = ReadPath(path);
		if (Enough(s.primary, need, connected) && Make(fs::path(dest).parent_path().native())) {
			if (Atomic(dest, write, replace)) {
				Observe(dest, rel);
				if (need > 4096) {
					uint64_t remaining;
					if (Available(s.primary, remaining)) CheckLow(remaining);
				}
				return true;
			}
			const DWORD error = GetLastError();
			// MoveFileEx reports ACCESS_DENIED for a locked destination on NTFS.
			if (ProtectedError(error) || ((error == ERROR_ACCESS_DENIED || !replace) && RawFile(dest))) return false;
		}
		Fallback(connected);
	}
	return Stage(rel, write, replace, need, false);
}

static uint64_t Size(const Path& p)
{
	WIN32_FILE_ATTRIBUTE_DATA a = {};
	return GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a) ?
		(static_cast<uint64_t>(a.nFileSizeHigh) << 32) + a.nFileSizeLow : 0;
}
static bool CopyManaged(const Path& from, const Path& to)
{
	const Path src = ReadPath(from);
	return WriteFileSafe(to, [&](FILE* out) {
		FILE* in = _wfopen(src.c_str(), L"rb");
		if (!in) return false;
		char buffer[16384];
		size_t n;
		while ((n = fread(buffer,1,sizeof buffer,in)) && fwrite(buffer,1,n,out)==n) {}
		const bool ok = !n && !ferror(in);
		fclose(in);
		return ok;
	}, false, Size(src));
}
static bool Erase(const Path& path)
{
	auto& s = State();
	const auto rel = Relative(path);
	if (rel.empty()) return DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
	if (!s.offline) {
		const Path dest = ReadPath(path);
		if (DeleteFileW(dest.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) {
			Observe(dest,rel);
			return true;
		}
		if (ProtectedError(GetLastError())) return false;
		Fallback(false);
	}
	return Stage(rel, [](FILE*) {}, true, 0, true);
}

static Path HashFile(const Path& path, FILE* copy);

// FILE_BASIC_INFO times are UTC in 100 ns units. Reject unset dates, common
// filesystem placeholders and clocks more than five minutes in the future.
static bool ReliableTime(LONGLONG stamp, LONGLONG now)
{
	constexpr LONGLONG unixEpoch = 116444736000000000LL;
	return stamp > unixEpoch && stamp <= now + 300LL * 10000000;
}

// Compare only competing edits. A known, unchanged baseline still accepts
// queued edits and resets regardless of clock skew. Recheck both snapshots
// and the queue generation after copying, before replacing the older file.
static bool RecoverOne(const Pending& p)
{
	auto& s = State();
	const Path local = s.local + p.rel, remote = s.primary + p.rel;
	LONGLONG remoteTime = 0, localTime = 0;
	const Path before = Fingerprint(remote, &remoteTime);
	if (before == L"?") return false;
	const bool exists = before != L"-";
	const bool immutable = exists && p.rel.starts_with(L"Images\\");
	const bool conflict = exists && !immutable && p.base != before;
	const Path staged = p.erased ? Path() : Fingerprint(local, &localTime);
	if (!p.erased && (staged == L"?" || staged == L"-")) return false;

	bool download = false, ambiguous = false;
	bool copy = !p.erased && !immutable;
	if (conflict && !p.erased) {
		FILETIME clock;
		GetSystemTimeAsFileTime(&clock);
		const LONGLONG now = (static_cast<LONGLONG>(clock.dwHighDateTime) << 32) | clock.dwLowDateTime;
		if (localTime == remoteTime || !ReliableTime(localTime, now) || !ReliableTime(remoteTime, now)) {
			const Path a = HashFile(local, nullptr), b = HashFile(remote, nullptr);
			if (a.empty() || b.empty()) return false;
			ambiguous = a != b;
			copy = false;
		} else {
			// Refresh the existing fallback in place if the H: edit is newer.
			download = remoteTime > localTime;
		}
	}
	const Path& src = download ? remote : local;
	const Path& dest = download ? local : remote;
	wchar_t tmp[MAX_PATH] = {};
	if (copy) {
		const auto dir = fs::path(dest).parent_path().native();
		bool connected;
		if (!Enough(download ? s.local : s.primary, Size(src), connected) ||
			!Make(dir) || !GetTempFileNameW(dir.c_str(), L"jef", 0, tmp)) return false;
		if (!CopyFileW(src.c_str(), tmp, FALSE)) { DeleteFileW(tmp); return false; }
	}
	std::lock_guard lock(s.mutex);
	auto current = s.pending.find(p.rel);
	if (current == s.pending.end() || current->second.generation != p.generation ||
		(!p.erased && Fingerprint(local) != staged) || Fingerprint(remote) != before) {
		if (*tmp) DeleteFileW(tmp);
		return false;
	}
	if (p.erased) {
		if (exists && !conflict && !DeleteFileW(remote.c_str())) return false;
	} else if (copy && !MoveFileExW(tmp, dest.c_str(), exists ? MOVEFILE_REPLACE_EXISTING : 0)) {
		DeleteFileW(tmp);
		return false;
	}
	const auto marker = Marker(p.rel);
	if (!DeleteFileW(marker.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) return false;
	s.observed[p.rel] = Fingerprint(remote);
	s.pending.erase(current);
	if (ambiguous)
		s.notice = "Jef kept both originals because their dates could not establish which was newer.\nUsing H: for " + Utf8(p.rel);
	else if (conflict && p.erased && !s.notice.starts_with("Jef kept"))
		s.notice = "Jef kept an H: file that changed during an offline deletion.";
	return true;
}

static void CheckStorage()
{
	auto& s = State();
	uint64_t bytes = 0;
	if (!Available(s.primary, bytes)) {
		if (!s.offline) Fallback(false);
		else s.reachable = false;
		// At startup the mapped drive may not yet contain a Jef directory.
		if (gTesting || GetDriveTypeW(L"H:\\") == DRIVE_NO_ROOT_DIR || !Prepare(s.primary) ||
			!Available(s.primary, bytes)) return;
	}
	s.reachable = true;
	CheckLow(bytes);
	if (!s.offline || !bytes || !Prepare(s.primary)) return;

	std::vector<Pending> work;
	{
		std::lock_guard lock(s.mutex);
		for (const auto& [rel, p] : s.pending) work.push_back(p);
	}
	auto order = [](const Pending& p) {
		if (p.rel.starts_with(L"Images\\")) return 0;
		if (p.rel.starts_with(L"Projects\\")) return 1;
		if (p.rel.starts_with(L"Boards\\")) return 2;
		if (p.rel.starts_with(L"Registry\\")) return 3;
		return 4;
	};
	std::stable_sort(work.begin(),work.end(),[&](const Pending& a,const Pending& b){ return order(a)<order(b); });
	for (const auto& p : work) if (!RecoverOne(p)) return;
	std::lock_guard lock(s.mutex);
	if (!s.pending.empty()) return;
	s.offline = false;
	s.failed = s.warnedLocal = false;
	if (!s.notice.starts_with("Jef kept")) s.notice = "Jef: local changes are synced. Saving to " + Utf8(s.primary);
}
static void StorageTick(bool modal)
{
	if (gTesting) return;
	Home();
	auto& s = State();
	const auto now = GetTickCount64();
	if (now >= s.nextCheck && !s.polling.exchange(true)) {
		s.nextCheck = now + 15000;
		try {
			std::thread([] {
				try { CheckStorage(); } catch (...) {}
				State().polling = false;
			}).detach();
		} catch (...) { s.polling = false; }
	}
	if (!modal) {
		auto notice = TakeNotice();
		if (!notice.empty()) RSStatus(notice.data(), 9000, nullptr, 0, nullptr, 0, nullptr);
	}
}
