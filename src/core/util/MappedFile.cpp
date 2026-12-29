#include "util/MappedFile.h"
#include <utility>
#ifdef _WIN32
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lodlite {

#ifdef _WIN32
MappedFile::MappedFile(const std::filesystem::path& path)
{
	HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (f == INVALID_HANDLE_VALUE)
		return;
	file_ = f;
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(f, &size))
		return;
	size_ = static_cast<size_t>(size.QuadPart);
	if (size_ == 0) {
		ok_ = true;
		return;
	}
	map_ = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
	if (!map_)
		return;
	data_ = static_cast<const uint8_t*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0));
	ok_ = data_ != nullptr;
}
#else
MappedFile::MappedFile(const std::filesystem::path& path)
{
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	struct stat st{};
	if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
		size_ = static_cast<size_t>(st.st_size);
		if (size_ == 0)
			ok_ = true;
		else if (void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0); p != MAP_FAILED) {
			data_ = static_cast<const uint8_t*>(p);
			ok_ = true;
		}
	}
	::close(fd);  // the mapping keeps the file
}
#endif

MappedFile::~MappedFile() { close(); }

MappedFile::MappedFile(MappedFile&& o) noexcept { *this = std::move(o); }

MappedFile& MappedFile::operator=(MappedFile&& o) noexcept
{
	if (this != &o) {
		close();
		file_ = std::exchange(o.file_, nullptr);
		map_ = std::exchange(o.map_, nullptr);
		data_ = std::exchange(o.data_, nullptr);
		size_ = std::exchange(o.size_, 0);
		ok_ = std::exchange(o.ok_, false);
	}
	return *this;
}

void MappedFile::close()
{
#ifdef _WIN32
	if (data_)
		UnmapViewOfFile(data_);
	if (map_)
		CloseHandle(map_);
	if (file_)
		CloseHandle(file_);
#else
	if (data_)
		::munmap(const_cast<uint8_t*>(data_), size_);
#endif
	file_ = map_ = nullptr;
	data_ = nullptr;
	size_ = 0;
	ok_ = false;
}

}
