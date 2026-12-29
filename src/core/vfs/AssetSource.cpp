#include "vfs/AssetSource.h"

#include "util/Text.h"

namespace lodlite::vfs {

std::string normalizePath(std::string_view path)
{
	std::string r = lowerPath(path);
	while (r.starts_with('\\'))
		r.erase(0, 1);
	if (r.starts_with("data\\"))
		r.erase(0, 5);
	return r;
}

}
