// SPDX-License-Identifier: GPL-3.0-or-later
#include "output.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace rc {

std::string git_toplevel_of(const std::string &path)
{
	std::error_code ec;
	fs::path p = fs::weakly_canonical(fs::absolute(path, ec), ec);
	if (ec)
		return std::string();
	for (;;) {
		if (fs::exists(p / ".git", ec))
			return p.string();
		if (!p.has_parent_path() || p.parent_path() == p)
			return std::string();
		p = p.parent_path();
	}
}

namespace {

// True when path lies strictly below <top>/build or <top>/test-out.
bool under_fixture_folder(const std::string &top, const std::string &path)
{
	std::error_code ec;
	const fs::path p = fs::weakly_canonical(fs::absolute(path, ec), ec);
	if (ec)
		return false;
	for (const char *allowed : {"build", "test-out"}) {
		const fs::path root = fs::path(top) / allowed;
		const fs::path rel = p.lexically_relative(root);
		if (!rel.empty() && *rel.begin() != ".." && rel != ".")
			return true;
	}
	return false;
}

}  // namespace

bool check_output_dir(const std::string &dir, bool fixture_output, std::string &err)
{
	const std::string top = git_toplevel_of(dir);
	if (top.empty())
		return true;
	if (fixture_output) {
		if (under_fixture_folder(top, dir))
			return true;
		err = "output " + dir + " is inside the git work tree " + top +
		      " but not under its build/ or test-out/ folder";
		return false;
	}
	err = "refusing to write generated code inside the git work tree " + top +
	      " (H1b: game-derived output stays outside every work tree; use a data folder)";
	return false;
}

bool check_paths(const std::string &elf, const std::string &dir, bool fixture_output, std::string &err)
{
	if (!check_output_dir(dir, fixture_output, err))
		return false;
	const std::string top = git_toplevel_of(dir);
	if (top.empty())
		return true;
	// The fixture exception: only for an input that was itself built or generated under the
	// same work tree's build/ or test-out/ (our fixtures and test programs).
	if (under_fixture_folder(top, elf))
		return true;
	err = "--fixture-output: the input " + elf + " is not under the build/ or test-out/ folder of " + top +
	      " (the exception is for our own fixtures only; game output stays outside every work tree)";
	return false;
}

bool write_files(const std::string &dir, const std::vector<GeneratedFile> &files, std::string &err)
{
	std::error_code ec;
	fs::create_directories(dir, ec);
	if (ec) {
		err = "cannot create " + dir + ": " + ec.message();
		return false;
	}
	for (const GeneratedFile &f : files) {
		const fs::path p = fs::path(dir) / f.name;
		// Rewrite only what changed, so a rebuild recompiles only the changed units.
		{
			std::ifstream in(p, std::ios::binary);
			if (in) {
				std::ostringstream old;
				old << in.rdbuf();
				if (old.str() == f.text)
					continue;
			}
		}
		std::ofstream o(p, std::ios::binary | std::ios::trunc);
		o << f.text;
		if (!o) {
			err = "cannot write " + p.string();
			return false;
		}
	}
	return true;
}

bool parse_address(const std::string &s, std::uint32_t &out)
{
	std::string t = s;
	if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X'))
		t = t.substr(2);
	if (t.empty() || t.size() > 8)
		return false;
	std::uint32_t v = 0;
	for (char ch : t) {
		unsigned d;
		if (ch >= '0' && ch <= '9')
			d = static_cast<unsigned>(ch - '0');
		else if (ch >= 'a' && ch <= 'f')
			d = static_cast<unsigned>(ch - 'a' + 10);
		else if (ch >= 'A' && ch <= 'F')
			d = static_cast<unsigned>(ch - 'A' + 10);
		else
			return false;
		v = (v << 4) | d;
	}
	out = v;
	return true;
}

bool read_entries_file(const std::string &path, std::vector<std::uint32_t> &out, std::string &err)
{
	std::ifstream in(path);
	if (!in) {
		err = "cannot open " + path;
		return false;
	}
	std::string line;
	int n = 0;
	while (std::getline(in, line)) {
		++n;
		const std::size_t hash = line.find('#');
		if (hash != std::string::npos)
			line.erase(hash);
		std::istringstream words(line);
		std::string w;
		while (words >> w) {
			std::uint32_t a;
			if (!parse_address(w, a)) {
				err = path + ":" + std::to_string(n) + ": not an address: " + w;
				return false;
			}
			out.push_back(a);
		}
	}
	return true;
}

}  // namespace rc
