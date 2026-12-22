#pragma once
// One home per Windows user, independent of the loaded ZBrush version.
// Logs, captures, build and installer files deliberately stay by the DLL.
#include <filesystem>
namespace jefstore {
namespace fs = std::filesystem;
using Path = std::wstring;

static Path Dir(const Path& p)
{
	if (p.empty()) return {};
	Path s = fs::path(p).lexically_normal().native();
	if (s.back() != L'\\') s += L'\\';
	return s;
}

static bool Make(const Path& dir)
{
	if (dir.empty()) return false;
	std::error_code ec;
	return fs::create_directories(dir, ec) || fs::is_directory(dir, ec);
}

static bool RawFile(const Path& path)
{
	const DWORD a = GetFileAttributesW(path.c_str());
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool Under(const Path& file, const Path& folder)
{
	const Path p = fs::path(file).lexically_normal().native();
	return !folder.empty() && _wcsnicmp(p.c_str(), folder.c_str(), folder.size()) == 0;
}

// A missing, disconnected or read-only home drive must not block local use.
// Probe the actual destinations, including rename rights needed for safe saves.
static bool Prepare(const Path& home)
{
	if (home.empty()) return false;
	for (const wchar_t* child : {L"Settings\\", L"Boards\\", L"Projects\\", L"Images\\", L"Registry\\"}) {
		const Path dir = home + child;
		if (!Make(dir)) return false;
		wchar_t probe[MAX_PATH] = {};
		if (!GetTempFileNameW(dir.c_str(), L"jef", 0, probe)) return false;
		const Path moved = Path(probe) + L".check";
		if (!MoveFileW(probe, moved.c_str())) {
			DeleteFileW(probe);
			return false;
		}
		if (!DeleteFileW(moved.c_str())) return false;
	}
	return true;
}

static Path Select(const Path& preferred, const Path& local, const Path& lastResort)
{
	if (Prepare(preferred)) return preferred;
	if (Prepare(local)) return local;
	Prepare(lastResort);
	return lastResort;
}

static Path EnvHome(const wchar_t* key)
{
	const wchar_t* p = _wgetenv(key);
	return p && *p ? Dir(p) + L"Jef\\" : Path();
}

// Do not replace a file another installation has already migrated or saved.
static void Seed(const Path& home, const std::vector<Path>& sources)
{
	const Path settings = home + L"Settings\\";
	for (const wchar_t* name : {L"hotkeys.txt", L"values.txt", L"anchor.txt", L"display.txt", L"views.txt",
		L"last_project.txt", L"reference_path.txt", L"last_board.txt", L"compat_checked.txt", L"board.txt"}) {
		const Path out = settings + name;
		if (RawFile(out)) continue;
		for (const Path& src : sources) {
			if (!src.empty() && RawFile(src + name) && CopyFileW((src + name).c_str(), out.c_str(), TRUE)) {
				SetFileAttributesW(out.c_str(), FILE_ATTRIBUTE_NORMAL);
				break;
			}
		}
	}
}

static Path InstallSource(const Path& dll)
{
	// RSInstall writes source.txt using the system code page.
	char bytes[MAX_PATH * 2] = {};
	if (FILE* f = _wfopen((dll + L"source.txt").c_str(), L"rb")) {
		fread(bytes, 1, sizeof bytes - 1, f);
		fclose(f);
	}
	wchar_t path[MAX_PATH] = {};
	if (!*bytes || !MultiByteToWideChar(CP_ACP, 0, bytes, -1, path, MAX_PATH)) return {};
	return Dir(path) + L"Jef_Data\\";
}

// Keep equal filenames from different directories distinct. Resolve .. and
// case variants before computing the key, including old relative .jef links.
static Path Key(const Path& input)
{
	Path p = fs::path(input).lexically_normal().native();
	if (!p.empty()) CharLowerBuffW(p.data(), static_cast<DWORD>(p.size()));
	uint64_t id = 14695981039346656037ull;
	for (wchar_t c : p) id = (id ^ c) * 1099511628211ull;
	wchar_t hex[17] = {};
	swprintf_s(hex, L"%016llx", static_cast<unsigned long long>(id));
	return hex;
}

static Path Label(const Path& path)
{
	Path name = fs::path(path).stem().native().substr(0, 48);
	return name.empty() ? L"Untitled" : name;
}

#include "JefRecovery.h"

static Path Settings() { return Home() + L"Settings\\"; }
static Path Boards() { return Home() + L"Boards\\"; }
static Path Projects() { return Home() + L"Projects\\"; }

static Path BoardFor(const Path& source, bool project, const Path& revision = {})
{
	if (!project && Under(Rebase(source), Boards())) return Rebase(source);
	const Path dir = Boards() + (project ? L"Projects\\" : L"Imported\\") + Key(revision.empty() ? source : source + L"|" + revision) + L"\\";
	Make(dir);
	return dir + Label(source) + L".jefboard";
}

static bool Image(const Path& file)
{
	return PathMatchSpecW(file.c_str(), L"*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.tif;*.tiff;*.gif;*.psd;*.jfif");
}

} // namespace jefstore
#include "JefImages.h"
namespace jefstore {

static Path ImportedProjectPath(const Path& src)
{
	return Projects() + Label(fs::path(src).parent_path().parent_path().native()) + L"-" + Key(src) + L"\\";
}

// Copy only data used by this project. A legacy folder may contain unrelated
// files. Publish the manifest last so interrupted migrations can be retried.
static Path ImportProject(const Path& path)
{
	const Path src = Dir(Rebase(path));
	if (src.empty() || Under(src, Projects())) return src;
	const Path dest = ImportedProjectPath(src);
	if (File(dest + L"project.jef")) return dest;
	Path manifest = src + L"project.jef";
	if (!File(manifest)) manifest = src + L"project.jref";
	FILE* f = _wfopen(manifest.c_str(), L"rb");
	if (!f) return src;
	bool ok = true;
	char line[8192];
	std::string rewritten;
	while (ok && fgets(line, sizeof line, f)) {
		char* bar = strchr(line, '|');
		if (!bar) { rewritten += line; continue; }
		*bar++ = 0;
		bar[strcspn(bar, "\r\n")] = 0;
		Path rel = Widen(bar);
		if (ImagePath(rel).empty() && Image(rel)) {
			const Path from = (fs::path(src) / rel).lexically_normal().native();
			if ((Under(from, src) || fs::path(rel).is_absolute()) && File(from)) {
				const Path ref = StoreImage(from);
				if (ref.empty()) { ok = false; break; }
				rel = ref;
			}
		}
		rewritten += std::string(line) + "|" + Utf8(rel) + "\n";
	}
	ok = ok && !ferror(f);
	fclose(f);
	if (!ok) return src;
	WIN32_FIND_DATAW entry = {};
	HANDLE h = FindFirstFileW((src + L"*").c_str(), &entry);
	if (h == INVALID_HANDLE_VALUE) return src;
	do {
		if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
		if (!PathMatchSpecW(entry.cFileName, L"display.txt;anchor.txt;view*_shape.bin;view*_subject.bin;view*_outline.bin;view*_mask.bin")) continue;
		const Path out = dest + entry.cFileName;
		if (!File(out) && !CopyManaged(src + entry.cFileName, out)) ok = false;
	} while (FindNextFileW(h, &entry));
	FindClose(h);
	if (!ok || (!WriteFileSafe(dest + L"project.jef", [&](FILE* out) { fputs(rewritten.c_str(), out); }, false) &&
		!File(dest + L"project.jef"))) return src;
	return dest;
}

static Path NewProject(const Path& owner)
{
	Home();
	bool connected;
	if (!State().offline && !Enough(State().primary,4096,connected)) Fallback(connected);
	const Path stem = Projects() + Label(owner) + L"-" + Key(owner);
	for (int i = 1; i < 10000; ++i) {
		const Path dir = stem + (i == 1 ? Path() : L"-" + std::to_wstring(i)) + L"\\";
		if (CreateDirectoryW(dir.c_str(), nullptr)) return dir;
		if (GetLastError() != ERROR_ALREADY_EXISTS) {
			if (!State().offline) { Fallback(false); return NewProject(owner); }
			Failed();
			break;
		}
	}
	return {};
}
} // namespace jefstore
