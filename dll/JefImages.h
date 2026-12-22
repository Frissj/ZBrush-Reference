#pragma once
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace jefstore {
// CNG streams large files without mapping them into the ZBrush address space.
struct Sha256 {
	BCRYPT_ALG_HANDLE algorithm = nullptr;
	BCRYPT_HASH_HANDLE hash = nullptr;
	Sha256() {
		if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0)
			BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
	}
	Sha256(const Sha256&) = delete;
	Sha256& operator=(const Sha256&) = delete;
	~Sha256() {
		if (hash) BCryptDestroyHash(hash);
		if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
	}
	bool Add(const unsigned char* bytes, size_t size) {
		while (size) {
			const ULONG n = static_cast<ULONG>(std::min<size_t>(size, 1024 * 1024));
			if (!hash || BCryptHashData(hash, const_cast<PUCHAR>(bytes), n, 0) < 0) return false;
			bytes += n;
			size -= n;
		}
		return true;
	}
	Path Finish() {
		unsigned char bytes[32];
		if (!hash || BCryptFinishHash(hash, bytes, sizeof bytes, 0) < 0) return {};
		const wchar_t hex[] = L"0123456789abcdef";
		Path s;
		for (unsigned char b : bytes) { s += hex[b >> 4]; s += hex[b & 15]; }
		return s;
	}
};

static bool Digest(const Path& id)
{
	return id.size() == 64 && id.find_first_not_of(L"0123456789abcdef") == Path::npos;
}

// The native file watcher sees reads even from our own DLL. Suppress only
// this thread's internal reads, never a simultaneous ZBrush open or save.
static thread_local bool internalRead = false;
struct InternalRead {
	bool previous = internalRead;
	InternalRead() { internalRead = true; }
	~InternalRead() { internalRead = previous; }
};

static Path HashFile(const Path& path, FILE* copy = nullptr)
{
	InternalRead skip;
	std::vector<BYTE> buffer(1024 * 1024);
	Sha256 sha;
	HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (h == INVALID_HANDLE_VALUE) return {};
	bool ok = false;
	DWORD n = 0;
	while (ReadFile(h, buffer.data(), static_cast<DWORD>(buffer.size()), &n, nullptr)) {
		if (!n) { ok = true; break; }
		if (!sha.Add(buffer.data(), n) || (copy && fwrite(buffer.data(), 1, n, copy) != n)) break;
	}
	CloseHandle(h);
	return ok ? sha.Finish() : Path();
}

static Path Images() { return Home() + L"Images\\"; }

// The label after the digest is only for the UI. No part of it is used
// to construct the physical path. Decoders detect the format from the bytes.
static Path ImageTarget(const Path& ref)
{
	if (!ref.starts_with(L"@Jef\\") || ref.size() < 71 || ref[69] != L'\\') return {};
	const Path id = ref.substr(5, 64);
	return Digest(id) ? Images() + id + L".img" : Path();
}
static Path ImagePath(const Path& ref) { return ReadPath(ImageTarget(ref)); }
static Path ImageRef(const Path& id, const Path& label)
{
	return L"@Jef\\" + id + L"\\" + fs::path(label).filename().native();
}

// Publish only complete, verified files. Concurrent imports of the same
// bytes converge on the same object without replacing an existing image.
template<class Emit> static Path Publish(const Path& id, const Path& name, uint64_t bytes, Emit emit)
{
	if (!Digest(id)) return {};
	const Path ref = ImageRef(id, name);
	const Path dest = ImageTarget(ref);
	if (dest.empty()) return {};
	return File(dest) || WriteFileSafe(dest, emit, false, bytes) || File(dest) ? ref : Path();
}

static Path StoreImage(const Path& source)
{
	if (source.empty() || !ImagePath(source).empty()) return source;
	if (Under(source, Images()) && Digest(fs::path(source).stem().native()))
		return ImageRef(fs::path(source).stem().native(), source);
	const Path id = HashFile(source);
	return Publish(id, source, Size(source), [&](FILE* out) { return HashFile(source, out) == id; });
}

static Path EmbeddedImage(const Path& name, const std::vector<unsigned char>& bytes)
{
	Sha256 sha;
	if (bytes.empty() || !sha.Add(bytes.data(), bytes.size())) return {};
	return Publish(sha.Finish(), name, bytes.size(), [&](FILE* out) {
		return fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
	});
}

static Path BoardImage(const Path& source)
{
	if (!ImagePath(source).empty() || !Image(source)) return source;
	const Path ref = StoreImage(source);
	return ref.empty() ? source : ref; // preserve unresolved legacy links
}
} // namespace jefstore
