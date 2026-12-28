#include "package.hpp"
#include "fileentry.hpp"
#include "util/tempfiles.hpp"
#include "zipentry.hpp"
#include <cstring>
#include <fstream>
#include <iostream>
#include <list>
#include <mutex>

namespace {
	inline bool is_sjis_lead(unsigned char c) { return c >= 0x80 && c <= 0xa0 || c >= 0xe0 && c <= 0xff; }
	inline unsigned char fold_byte(unsigned char c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; }

	// fn runs on the first byte of every character: the trail byte of a sjis pair can be an ascii letter.
	template<class Fn> inline void eachChar(const char* data, int len, const Fn& fn) {
		for (int i = 0; i < len; i += is_sjis_lead((unsigned char) data[i]) ? 2 : 1) fn(i);
	}
	// fn runs on every component and returns false to stop the walk; empty ones are skipped, '/' is never a trail byte.
	template<class Fn> inline void eachSegment(std::string_view path, const Fn& fn) {
		size_t len = path.size(), begin = 0;
		for (size_t i = 0; i <= len; ++i) {
			if (i != len && path[i] != '/') continue;
			if (i > begin && !fn(begin, i)) return;
			begin = i + 1;
		}
	}
	// Where the extension of the last component starts, or the end when it has none; '.' is never a trail byte.
	inline int extStart(std::string_view name) {
		size_t slash = name.find_last_of('/');
		size_t base = slash == std::string_view::npos ? 0 : slash + 1;
		size_t dot = name.substr(base).find_last_of('.');
		return dot == std::string_view::npos ? (int) name.size() : (int) (base + dot);
	}
	inline void foldNameBytes(char* data, int len) {
		eachChar(data, len, [&](int i) { data[i] = fold_byte(data[i]); });
	}
	// Fold the path structure; escaped counts the '..' that walked past the package root.
	inline int foldPathBytes(char* data, int len, int& escaped) {
		eachChar(data, len, [&](int i) { if (data[i] == '\\') data[i] = '/'; }); // 0x5C is a valid sjis trail byte

		int w = 0, kept = 0; // output is written into the prefix, it is never longer than the input
		eachSegment(std::string_view(data, len), [&](size_t r, size_t e) {
			int seg = (int) (e - r);
			if (seg == 2 && data[r] == '.' && data[r + 1] == '.') {
				if (!kept) ++escaped;
				else {
					int k = w; while (k > 0 && data[k - 1] != '/') --k;
					w = k ? k - 1 : 0; --kept;
				}
			} else if (seg > 1 || data[r] != '.') {
				if (kept) data[w++] = '/';
				std::memmove(data + w, data + r, seg);
				w += seg; ++kept;
			}
			return true;
		});
		return w;
	}
	// Order that ignores ascii case; a sjis pair is compared raw, and equal modulo case is what iEquals means.
	inline int compareNameBytes(std::string_view a, std::string_view b) {
		size_t i = 0;
		bool trail = false; // the previous byte was a sjis lead in both names
		while (i < a.size() && i < b.size()) {
			unsigned char ca = a[i], cb = b[i];
			if (ca != cb) {
				if (trail || is_sjis_lead(ca) || is_sjis_lead(cb)) return ca < cb ? -1 : 1;
				unsigned char fa = fold_byte(ca), fb = fold_byte(cb);
				if (fa != fb) return fa < fb ? -1 : 1; // only a case difference: the order depends on what follows
			}
			trail = !trail && is_sjis_lead(ca);
			++i;
		}
		if (a.size() == b.size()) return 0;
		return a.size() < b.size() ? -1 : 1;
	}
}

static inline std::string_view createNormalizedName(const std::string_view& str) {
	int len = str.size();
	char* buffer = new char[len + 1];
	std::memcpy(buffer, str.data(), len);
	int escaped = 0;
	len = foldPathBytes(buffer, len, escaped);
	foldNameBytes(buffer, len);
	int dotPos = extStart(std::string_view(buffer, len));
	buffer[len] = '\0';

	return std::string_view(buffer, dotPos);
}

ShadyCore::Package::Key::Key(const std::string_view& str)
	: name(createNormalizedName(str)), fileType(FileType::get(FileType::getExtValue(name.data() + name.size()))) {}

ShadyCore::Package::Key::Key(const std::string_view& str, FileType::Type type)
	: name(createNormalizedName(str)), fileType(type, FileType::FORMAT_UNKNOWN) {}

//-------------------------------------------------------------
// File tree
//-------------------------------------------------------------

int ShadyCore::Package::Tree::formatPath(std::string& path) {
	int escaped = 0;
	int len = foldPathBytes(path.data(), (int) path.size(), escaped);
	path.resize(len);
	return escaped;
}

// Equivalent only when the two names have one length and differ nowhere but in ASCII case, so the map keeps a strict order.
bool ShadyCore::Package::Tree::ICaseLess::operator()(const std::string_view& a, const std::string_view& b) const noexcept {
	return compareNameBytes(a, b) < 0;
}

bool ShadyCore::Package::Tree::iEquals(const std::string_view& a, const std::string_view& b) {
	return compareNameBytes(a, b) == 0;
}

// Fast path for clustered keys: resume from the cached chain below the first component that differs.
ShadyCore::Package::Tree::Node& ShadyCore::Package::Tree::descend(std::string_view dir) {
	if (iEquals(dir, lastDir)) return *pathCache.back();

	// Components shared with the cached chain resume it; from the first one that differs the walk is ours.
	size_t plen = lastDir.size(), pb = 0;
	size_t index = 0;
	Node* node = nullptr;
	eachSegment(dir, [&](size_t r, size_t e) {
		std::string_view seg = dir.substr(r, e - r);
		if (!node) {
			size_t pe = pb; while (pe < plen && lastDir[pe] != '/') ++pe;
			if (pe > pb && iEquals(seg, lastDir.substr(pb, pe - pb))) { pb = pe + 1; ++index; return true; }
			node = pathCache[index];
			pathCache.resize(index + 1); // what the cache holds past dir is no longer ours
		}
		auto next = node->dirs.find(seg);
		if (next == node->dirs.end()) next = node->dirs.emplace(std::string(seg), Node()).first;
		node = &next->second;
		pathCache.push_back(node);
		++index;
		return true;
	});
	if (!node) { pathCache.resize(index + 1); node = pathCache[index]; } // dir is a prefix of lastDir

	lastDir.assign(dir.data(), dir.size());
	return *node;
}

void ShadyCore::Package::Tree::add(std::string_view fullPath, FileType::Type type, uint32_t size) {
	if (!root) return;

	size_t slash = fullPath.find_last_of('/');
	Node* node = slash == std::string_view::npos ? root.get() : &descend(fullPath.substr(0, slash));

	Entry item;
	item.name.assign(fullPath.substr(slash + 1));
	int begin = extStart(item.name);
	char ext[5] = {0}; // getExtValue reads at most 4 bytes, and its extensions are lowercase
	std::memcpy(ext, item.name.data() + begin, std::min<int>((int) item.name.size() - begin, 4));
	foldNameBytes(ext, 4);
	item.extValue = FileType::getExtValue(ext);
	item.type = type;
	item.size = size;
	node->files.push_back(std::move(item));
	++count;
}

void ShadyCore::Package::Tree::addDir(std::string_view dir) {
	if (!root || dir.empty() || dir == ".") return; // the package root itself is not a node
	descend(dir);
}

void ShadyCore::Package::Tree::remove(std::string_view fullPath, FileType::Type type) {
	if (!root) return;

	struct Step { Node* parent; Node* node; std::string name; };
	std::vector<Step> steps;
	Node* node = root.get();
	bool missingDir = false;
	eachSegment(fullPath, [&](size_t r, size_t e) {
		std::string_view seg = fullPath.substr(r, e - r);
		if (e == fullPath.size()) {
			auto& files = node->files;
			for (size_t j = files.size(); j-- > 0;) { // scan backwards: the newest copy goes first
				if (files[j].type != type || !iEquals(files[j].name, seg)) continue;
				files.erase(files.begin() + j);
				--count;
				return true;
			}
			return false; // the entry was never in the tree, its directories may still be empty now
		}
		auto next = node->dirs.find(seg);
		if (next == node->dirs.end()) { missingDir = true; return false; }
		steps.push_back({ node, &next->second, next->first });
		node = &next->second;
		return true;
	});
	if (missingDir) return;

	// A directory only disappears once nothing is left in it.
	bool removed = false;
	for (size_t s = steps.size(); s-- > 0;) {
		if (!steps[s].node->empty()) break;
		steps[s].parent->dirs.erase(steps[s].name);
		removed = true;
	}
	if (removed) invalidate(); // a cached node may be gone now
}

// Copy of a child tree. Call after child->entries has been merged: the caller removes whatever
// collided and did not transfer.
void ShadyCore::Package::Tree::mergeFrom(const Tree& child) {
	if (!child.root) return;
	create();
	copyNode(*root, *child.root);
	count += child.count;
}

void ShadyCore::Package::Tree::copyNode(Node& dst, const Node& src) {
	dst.files.reserve(dst.files.size() + src.files.size());
	for (auto& file : src.files) dst.files.push_back(file);
	for (auto& dir : src.dirs) {
		auto next = dst.dirs.find(dir.first);
		if (next == dst.dirs.end()) next = dst.dirs.emplace(dir.first, Node()).first; // the parent's spelling wins
		copyNode(next->second, dir.second);
	}
}

// Directories first, then files, each in ascending case-insensitive order. Sorted once per load.
void ShadyCore::Package::Tree::sortNode(Node& node) {
	std::sort(node.files.begin(), node.files.end(), entryLess);
	for (auto& dir : node.dirs) sortNode(dir.second);
}

void ShadyCore::Package::Tree::sort() {
	if (root) sortNode(*root);
}

const ShadyCore::Package::Tree::Node* ShadyCore::Package::Tree::find(std::string_view dir, std::string* canonical) const {
	if (!root) return nullptr;

	const Node* node = root.get();
	bool missing = false; // a component we do not have, so the query matches nothing
	eachSegment(dir, [&](size_t r, size_t e) {
		auto next = node->dirs.find(dir.substr(r, e - r));
		if (next == node->dirs.end()) { missing = true; return false; }
		if (canonical) { if (canonical->empty()) canonical->assign(next->first); else { canonical->push_back('/'); canonical->append(next->first); } }
		node = &next->second;
		return true;
	});
	return missing ? nullptr : node;
}

// Flatten a subtree into the result, up to maxDepth components below the queried directory.
// Names are relative to the queried directory; directories get a trailing '/'.
void ShadyCore::Package::Tree::collectNode(const Node& node, std::string& prefix, Result& out,
		uint32_t depth, uint32_t maxDepth) {
	if (depth >= maxDepth) return; // this node's contents are already out of range

	for (auto& file : node.files) {
		Entry item = file;
		if (!prefix.empty()) item.name.insert(0, prefix);
		out.list.push_back(std::move(item));
	}

	for (auto& dir : node.dirs) {
		prefix.append(dir.first);
		prefix.push_back('/');
		collectNode(dir.second, prefix, out, depth + 1, maxDepth);
		prefix.resize(prefix.size() - dir.first.size() - 1);

		Entry item{};
		item.name = dir.first;
		if (!prefix.empty()) item.name.insert(0, prefix);
		item.name.push_back('/');
		item.type = Entry::TYPE_DIR;
		out.list.push_back(std::move(item));
	}
}

ShadyCore::Package::Tree::Result ShadyCore::Package::Tree::query(std::string_view dir, uint32_t maxDepth) const {
	Result out;
	const Node* node = find(dir, &out.path);
	if (!node) return out;
	out.ok = true;

	std::string prefix;
	collectNode(*node, prefix, out, 0, maxDepth);

	std::sort(out.list.begin(), out.list.end(), entryLess);
	return out;
}

ShadyCore::Package::~Package() {
	for (auto& entry : entries) {
		if (!entry.second->isOpen()) delete entry.second;
		else entry.second->markAsDisposable();
	}
}

ShadyCore::Package::iterator ShadyCore::Package::insert(const std::string_view& name, BasePackageEntry* entry) {
	std::string display(name);

	if (Tree::formatPath(display) > 0 || display.empty()) { // a '..' walked past the package root
		delete entry;
		return end();
	}

	std::unique_lock lock(*this);
	auto result = entries.emplace(display, entry);
	if (!result.second) {
		delete entry;
		return end();
	}
	// the tree keeps the case the name came in with, only the map key stays normalized
	tree.add(display, result.first->first.fileType.type, entry->getSize());
	return result.first;
}

ShadyCore::Package::Package(const std::filesystem::path& basePath, const std::filesystem::path& root) : basePath(basePath) {
	if (std::filesystem::is_directory(basePath)) { loadDir(basePath, root); return; }
	if (!std::filesystem::is_regular_file(basePath))
		throw std::runtime_error("'" + basePath.string() + "' isn't a file or directory.");

	char magicWord[6];
	std::ifstream input(basePath, std::ios::binary);
	input.unsetf(std::ios::skipws);
	input.read(magicWord, 6);
	input.close();

	auto prepend = std::filesystem::relative(basePath.parent_path(), std::filesystem::is_regular_file(root) ? root.parent_path() : root).lexically_normal().string();
	if (prepend == ".") prepend = "";
	else if (!prepend.empty()) prepend.append("/");

	if (strncmp(magicWord, "PK\x03\x04", 4) == 0 || strncmp(magicWord, "PK\x05\x06", 4) == 0 ) {
		loadZip(basePath, prepend);
	} else {
		loadData(basePath, prepend);
	}
}

// class StreamPackageEntry : public BasePackageEntry {
// private:
// 	std::istream& stream;
// public:
// 	inline StreamPackageEntry(int id, std::istream& stream, const char* name, unsigned int size) : BasePackageEntry(id, name, size), stream(stream) {};

// 	inline EntryType getType() const final { return TYPE_STREAM; }
// 	inline std::istream& open() final { return stream; }
// 	inline bool isOpen() const final { return true; }
// 	inline void close() final {}
// };

// ShadyCore::Package::iterator ShadyCore::Package::rename(iterator i, const std::string& name) {
// 	std::lock_guard lock(*this);
// 	//setDirty();
// 	// TODO normalize name?
// 	BasePackageEntry* entry = i->second;
// 	entries.erase(i);
// 	auto result = entries.try_emplace(name, entry);
// 	if (result.second) {
// 		return result.first;
// 	} else {
// 		// TODO collision
// 		delete entry;
// 		return end();
// 	}
// }

namespace ShadyCore {
	class AliasPackageEntry : public BasePackageEntry {
	protected:
		BasePackageEntry& entry;
	public:
		inline AliasPackageEntry(Package* parent, BasePackageEntry& entry) : BasePackageEntry(parent, entry.getSize()), entry(entry) {}

		inline StorageType getStorage() const final { return entry.getStorage(); }
		inline std::istream& open() final { ++openCount; return entry.open(); }
		inline void close(std::istream& s) final {
			entry.close(s);
			if (openCount > 0) --openCount;
			if (disposable && !openCount) delete this;
		}
	};
}

ShadyCore::Package::iterator ShadyCore::Package::alias(const std::string_view& name, BasePackageEntry& entry) {
	BasePackageEntry* newEntry = new AliasPackageEntry(entry.getParent(), entry);
	return insert(name, newEntry);
}

void ShadyCore::Package::save(const std::filesystem::path& filename, Mode mode) {
	if (mode == DIR_MODE) return saveDir(filename);

	std::filesystem::path target = std::filesystem::absolute(filename);
	if (!std::filesystem::exists(target.parent_path()))
		std::filesystem::create_directories(target.parent_path());

	std::filesystem::path tempFile = ShadyUtil::TempFile();
	if (mode == DATA_MODE) saveData(tempFile);
	if (mode == ZIP_MODE) saveZip(tempFile);

	std::error_code err;
	std::filesystem::rename(tempFile, target, err);
	if (!err)
		return;
	std::filesystem::remove(target, err);
	std::filesystem::copy(tempFile, target);
	std::filesystem::remove(tempFile);
}

ShadyCore::FileType ShadyCore::Package::iterator::fileType() const {
	FileType ft = operator*().first.fileType;
	if (ft.format != FileType::FORMAT_UNKNOWN) return ft;

	switch(ft.type) {
	case FileType::TYPE_TEXT:
		ft.format = ft.extValue == FileType::getExtValue(".cv0")
			&& this->entry().getStorage() != BasePackageEntry::TYPE_ZIP
			? FileType::TEXT_GAME : FileType::TEXT_NORMAL;
		break;
	case FileType::TYPE_TABLE:
		ft.format = ft.extValue == FileType::getExtValue(".cv1")
			&& this->entry().getStorage() != BasePackageEntry::TYPE_ZIP
			? FileType::TABLE_GAME : FileType::TABLE_CSV;
		break;
	case FileType::TYPE_LABEL:
		ft.format = ft.extValue == FileType::getExtValue(".sfl")
			? FileType::LABEL_RIFF : FileType::LABEL_LBL;
		break;
	case FileType::TYPE_IMAGE:
		ft.format = ft.extValue == FileType::getExtValue(".cv2")
			? FileType::IMAGE_GAME : FileType::getExtValue(".png")
			? FileType::IMAGE_PNG : FileType::IMAGE_BMP;
		break;
	case FileType::TYPE_PALETTE:
		ft.format = ft.extValue == FileType::getExtValue(".pal")
			? FileType::PALETTE_PAL : FileType::PALETTE_ACT;
		break;
	case FileType::TYPE_SFX:
		ft.format = ft.extValue == FileType::getExtValue(".cv3")
			? FileType::SFX_GAME : FileType::SFX_WAV;
		break;
	case FileType::TYPE_BGM:
		ft.format = FileType::BGM_OGG;
		break;
	case FileType::TYPE_TEXTURE:
		ft.format = FileType::TEXTURE_DDS;
		break;
	case FileType::TYPE_SCHEMA:
		if (ft.extValue == FileType::getExtValue(".dat")) {
			ft.format = FileType::SCHEMA_GAME_GUI;
		} else if(ft.extValue == FileType::getExtValue(".pat")) {
			auto& name = this->name();
			if (name.size() >= 6 && name.ends_with("effect")
				|| name.size() >= 5 && name.ends_with("stand"))
				ft.format = FileType::SCHEMA_GAME_ANIM;
			else ft.format = FileType::SCHEMA_GAME_PATTERN;
		} else if(ft.extValue == FileType::getExtValue(".xml")) {
			ft.format = FileType::SCHEMA_XML;
		}
		break;
	}

	return ft;
}

ShadyCore::PackageEx::~PackageEx() {
	for (auto& group : groups) {
		delete group;
	}
}

ShadyCore::Package* ShadyCore::PackageEx::merge(Package* child) {
	std::scoped_lock lock(*this, *child);
	groups.push_back(child);
	entries.merge(child->entries);
	if (child->tree.root) {
		tree.mergeFrom(child->tree);
		for (auto& entry : child->entries) tree.remove(entry.first.fullName(), entry.first.fileType.type);
	}

	return child;
}

ShadyCore::Package* ShadyCore::PackageEx::merge(const std::filesystem::path& filename) {
	if (useBasePathAsRoot) {
		std::filesystem::path relPath = filename.is_relative() ? filename
			: filename.lexically_relative(basePath.is_relative() ? std::filesystem::current_path() / basePath : basePath);
		if (relPath.string().starts_with("..") || !relPath.is_relative()) return nullptr;
		return merge(new Package(basePath / relPath, basePath));
	} else {
		return merge(new Package(filename.is_relative() ? basePath / filename : filename));
	}
}

ShadyCore::Package* ShadyCore::PackageEx::demerge(Package* child) {
	std::scoped_lock lock(*this, *child);
	//auto iter = std::find(groups.begin(), groups.end(), child);
	auto iter = groups.begin(); while(iter != groups.end() && *iter != child) ++iter;
	if (iter == groups.end()) return 0;

	groups.erase(iter);
	auto i = entries.begin(); while(i != entries.end()) {
		if (child == i->second->getParent()) {
			tree.remove(i->first.fullName(), i->first.fileType.type); // the child keeps its own tree; only our copy goes back
			child->entries.insert(entries.extract(i++));
		} else ++i;
	}

	return child;
}

// ShadyCore::Package::iterator ShadyCore::PackageEx::erase(iterator i) {
// 	std::unique_lock lock(*this);

// 	if (i->second->getParent() == this) {
// 		delete i->second;
// 		return entries.erase(i);
// 	} else {
// 		// TODO fix locks
// 		Package* parent = i->second->getParent();
// 		auto result = parent->entries.insert(entries.extract(i++));
// 		if (!result.inserted) throw std::logic_error("Error reinserting node to parent. This should not happen!"); // TODO test and remove
// 		return i;
// 	}
// }

bool ShadyCore::PackageEx::erase(const std::string_view& name) {
	std::unique_lock lock(*this);
	// lock context is required, don't simplify this function
	iterator i = find(name);

	if (i != end()) {
		if (!i->second->isOpen()) delete i->second;
		else i->second->markAsDisposable();
		tree.remove(i->first.fullName(), i->first.fileType.type);
		entries.erase(i);
		return true;
	}

	return false;
}

void ShadyCore::PackageEx::erase(Package* package) {
	{ std::scoped_lock lock(*this, *package);
	if (!std::erase(groups, package)) return;

	auto i = begin(); while(i != end()) {
		if (package == i.entry().getParent()) {
			if (!i->second->isOpen()) delete i->second;
			else i->second->markAsDisposable();
			tree.remove(i->first.fullName(), i->first.fileType.type);
			i = entries.erase(i);
		} else ++i;
	}}

	delete package;
}

void ShadyCore::PackageEx::clear() {
	std::unique_lock lock(*this);
	for (auto& entry : entries) {
		if (!entry.second->isOpen()) delete entry.second;
		else entry.second->markAsDisposable();
	} entries.clear();
	tree.clear();
	for (auto group : groups) {
		delete group;
	} groups.clear();
}
