#pragma once
// A shared, file-backed index. Each entry is replaced atomically, without
// holding a database lock on a network share while hashing a large .zpr.
#include <deque>
namespace jefindex {
using jefstore::Path;
using jefstore::InternalRead;
struct Record {
	Path path, stamp, project, board, hash;
	bool HasData() const { return !project.empty() || !board.empty(); }
};
static Path Registry() { return jefstore::Home() + L"Registry\\"; }
static Path ByPath(const Path& p) { return Registry() + L"p-" + jefstore::Key(p) + L".txt"; }
static Path ByHash(const Path& id) { return Registry() + L"h-" + id + L".txt"; }

// A fast cache key for the exact same ZBrush save. A new path or changed
// stamp always requires a full content match unless the save was observed.
static Path Stamp(const Path& p)
{
	InternalRead skip;
	HANDLE h = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return {};
	BY_HANDLE_FILE_INFORMATION info = {};
	FILE_BASIC_INFO basic = {};
	const bool ok = GetFileInformationByHandle(h, &info) != 0;
	GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic);
	CloseHandle(h);
	if (!ok || (!info.nFileSizeHigh && !info.nFileSizeLow)) return {};
	wchar_t stamp[128] = {};
	swprintf_s(stamp, L"%08lx%08lx-%08lx%08lx-%08lx%08lx-%08lx-%016llx", info.nFileSizeHigh, info.nFileSizeLow,
		info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime, info.nFileIndexHigh, info.nFileIndexLow,
		info.dwVolumeSerialNumber, static_cast<unsigned long long>(basic.ChangeTime.QuadPart));
	return stamp;
}
static Path Pack(const Path& p) { return jefstore::Portable(p); }
static Path Unpack(const Path& p) { return jefstore::Expand(p); }
static bool Write(const Path& dest, const Record& r)
{
	return jefstore::WriteFileSafe(dest, [&](FILE* f) {
		fprintf(f, "Jef registry 1\n%s\n%s\n%s\n%s\n%s\n", Utf8(r.path).c_str(), Utf8(r.stamp).c_str(),
			Utf8(Pack(r.project)).c_str(), Utf8(Pack(r.board)).c_str(), Utf8(r.hash).c_str());
	});
}
static bool Read(const Path& source, Record& r)
{
	FILE* f = jefstore::OpenRead(source);
	if (!f) return false;
	char line[6][2048] = {};
	int n = 0;
	while (n < 6 && fgets(line[n], sizeof line[n], f)) {
		line[n][strcspn(line[n], "\r\n")] = 0;
		++n;
	}
	fclose(f);
	if (n != 6 || strcmp(line[0], "Jef registry 1") || !line[1][0] || !line[2][0]) return false;
	r = {Widen(line[1]), Widen(line[2]), Unpack(Widen(line[3])), Unpack(Widen(line[4])), Widen(line[5])};
	return r.hash.empty() || jefstore::Digest(r.hash);
}
static bool Known(const Path& zpr, const Path& stamp, Record& r)
{
	return !stamp.empty() && Read(ByPath(zpr), r) && !_wcsicmp(r.path.c_str(), zpr.c_str()) && r.stamp == stamp;
}
static bool Content(const Path& id, Record& r)
{
	return jefstore::Digest(id) && Read(ByHash(id), r) && r.hash == id;
}

// No worker ever calls ZBrush or changes the live board. Restore results are
// consumed on its UI thread only if this is still the same open/edit session.
struct Job {
	Record record;
	uint64_t open = 0, refs = 0, board = 0;
};
struct Work {
	std::mutex mutex;
	std::deque<Job> jobs, results;
	bool running = false;
};
static Work& Queue() { static auto* q = new Work(); return *q; }
static void Process(Job job)
{
	auto& r = job.record;
	if (r.stamp.empty() || Stamp(r.path) != r.stamp) return;
	Record known;
	if (!job.open && Known(r.path, r.stamp, known) && !known.hash.empty()) {
		Write(ByHash(known.hash), known);
		return;
	}
	Path hash;
	for (int attempt = 0; attempt < 4 && hash.empty(); ++attempt) {
		if (attempt) Sleep(100 * attempt);
		hash = jefstore::HashFile(r.path);
	}
	if (hash.empty() || Stamp(r.path) != r.stamp) {
		ProjectLog("registry: project changed or could not be hashed:", r.path);
		return;
	}
	if (job.open) {
		Record match;
		if (!Content(hash, match) || !match.HasData()) return;
		r.project = match.project;
		r.board = match.board;
		r.hash = hash;
		auto& q = Queue();
		std::lock_guard guard(q.mutex);
		q.results.push_back(std::move(job));
		return;
	}
	// New references might have been assigned while the file was being
	// read. Publish the association for the latest matching save only.
	if (!Known(r.path, r.stamp, known)) return;
	known.hash = hash;
	if (Write(ByHash(hash), known)) {
		Record current;
		if (Known(r.path, r.stamp, current) && current.project == known.project && current.board == known.board)
			Write(ByPath(r.path), known);
		ProjectLog("registry: SHA-256 indexed:", r.path);
	}
}
static void Drain()
{
	auto& q = Queue();
	for (;;) {
		Job next;
		{
			std::lock_guard guard(q.mutex);
			if (q.jobs.empty()) { q.running = false; return; }
			next = std::move(q.jobs.front());
			q.jobs.pop_front();
		}
		try { Process(std::move(next)); }
		catch (...) { ProjectLog("registry: indexing failed", L""); }
	}
}
static void Enqueue(Job job)
{
	auto& q = Queue();
	std::lock_guard guard(q.mutex);
	// Repeated close/rename notifications of one save need one hash.
	std::erase_if(q.jobs, [&](const Job& j) {
		return (j.open && job.open) || !_wcsicmp(j.record.path.c_str(), job.record.path.c_str());
	});
	q.jobs.push_back(std::move(job));
	if (q.running) return;
	q.running = true;
	try {
		if (!gTesting) {
			HMODULE module = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
				reinterpret_cast<LPCWSTR>(&Drain), &module);
		}
		std::thread(Drain).detach();
	} catch (...) { q.running = false; }
}
static bool Next(Job& job)
{
	auto& q = Queue();
	std::lock_guard guard(q.mutex);
	if (q.results.empty()) return false;
	job = std::move(q.results.front());
	q.results.pop_front();
	return true;
}

static bool Register(const Path& zpr, const Path& project, const Path& board, bool referencesOnly = false)
{
	Record r{zpr, Stamp(zpr), project, board, {}}, old;
	if (r.stamp.empty()) return false;
	if (Known(zpr, r.stamp, old)) {
		r.hash = old.hash;
		if (referencesOnly) r.board = old.board;
	}
	if (!Write(ByPath(zpr), r)) return false;
	if (!r.hash.empty()) return Write(ByHash(r.hash), r);
	Enqueue({r});
	return true;
}
} // namespace jefindex
