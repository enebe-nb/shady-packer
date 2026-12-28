#include "../lualibs.hpp"
#include "../script.hpp"
#include "../logger.hpp"
#include "../../Core/package.hpp"
#include "../../Core/dataentry.hpp"
#include "../../Core/fileentry.hpp"
#include "../../Core/util/tempfiles.hpp"
#include "../../Core/reader.hpp"
#include <LuaBridge/LuaBridge.h>
#include <LuaBridge/RefCountedPtr.h>
#include <unordered_map>

using namespace luabridge;

namespace {
	std::unordered_map<ShadyLua::LuaScript*, ShadyCore::PackageEx*> packageMap;
	std::shared_mutex packageMapLock;

	struct charbuf : std::streambuf {
		inline charbuf(const char* begin, const char* end) {
			this->setg((char*)begin, (char*)begin, (char*)end);
		}
	};
}

// ---- LoaderHook ---
static void* __stdcall LoaderHook_replFn(const char* filename, unsigned int* _size, unsigned int* _offset);
using LoaderHook = ShadyLua::CallHook<0x0040d227, LoaderHook_replFn>;
LoaderHook::typeFn LoaderHook::origFn = reinterpret_cast<LoaderHook::typeFn>(0x0041c080);
static void* __stdcall LoaderHook_replFn(const char* filename, unsigned int* _size, unsigned int* _offset) {
	int esi_value;
	__asm mov esi_value, esi

	{ std::shared_lock guard(packageMapLock);
		for (auto& pair : packageMap) {
			auto& package = pair.second;
			auto iter = package->find(filename);
			if (iter == package->end()) continue;
			auto inputType = iter.fileType();
			auto outputType = ShadyCore::GetDataPackageDefaultType(inputType, iter->second);
			// TODO reduce copying
			auto stream = new std::stringstream(std::ios::in|std::ios::out|std::ios::binary);
			auto& input = iter.open();
			ShadyCore::convertResource(inputType.type,
							inputType.format, input,
							outputType.format, *stream);
			iter.close(input);
			*_size = iter->second->getSize();
			*_offset = 0x40000000; // just to hold a value
			*(int*)esi_value = ShadyCore::stream_reader_vtbl;
			return stream;
		}
	}

	// return __readerCreate(filename, _size, _offset);
	__asm {
		push _offset;
		push _size;
		push filename;
		mov esi, esi_value;
		call LoaderHook::origFn;
		mov esi_value, eax;
	} return (void*)esi_value;
}

void ShadyLua::RemoveLoaderEvents(LuaScript* script) {
	std::unique_lock lock(packageMapLock);
	packageMap.erase(script);
}

static bool loader_addAlias(const char* alias, const char* target, lua_State* L) {
	std::shared_lock guard(packageMapLock);
	auto package = packageMap[ShadyLua::ScriptMap[L]];

	std::string s_alias(alias);
	ShadyCore::Package::underlineToSlash(s_alias);
	std::string s_target(target);
	ShadyCore::Package::underlineToSlash(s_target);

	auto iter = package->find(s_target);
	if (iter == package->end()) { Logger::Error("Target resource was not found."); return false; }

	return package->alias(s_alias, iter.entry()) != package->end();
}

static int loader_addData(lua_State* L) {
	const char* alias = luaL_checkstring(L, 1);
	std::string s_alias(alias);
	ShadyCore::Package::underlineToSlash(s_alias);

	size_t dataSize; const char* data = luaL_checklstring(L, 2, &dataSize);
	charbuf buffer(data, data+dataSize);
	std::istream input(&buffer);

	std::shared_lock guard(packageMapLock);
	auto package = packageMap[ShadyLua::ScriptMap[L]];
	lua_pushboolean(L, package->insert(s_alias, input) != package->end());
	return 1;
}

static bool loader_addResource(std::string alias, RefCountedObjectPtr<ShadyLua::ResourceProxy> proxy, lua_State* L) {
	auto outputType = ShadyCore::GetDataPackageDefaultType(proxy->type, proxy->resource);
	ShadyCore::Package::underlineToSlash(alias);
	alias = alias.substr(0, alias.find_last_of('.')); outputType.appendExtValue(alias); // replace extension
	auto tempFile = ShadyUtil::TempFile();
	std::ofstream output(tempFile, std::ios::binary);
	ShadyCore::getResourceWriter(outputType)(proxy->resource, output);

	std::shared_lock guard(packageMapLock);
	auto package = packageMap[ShadyLua::ScriptMap[L]];
	return package->insert(alias, new ShadyCore::FilePackageEntry(package, tempFile, true)) != package->end();
}

static bool loader_addFile(const char* alias, const char* filename, lua_State* L) {
	std::string s_alias(alias);
	ShadyCore::Package::underlineToSlash(s_alias);

	std::shared_lock guard(packageMapLock);
	ShadyCore::PackageEx* package = reinterpret_cast<ShadyCore::PackageEx*>(packageMap[ShadyLua::ScriptMap[L]]);

	return package->insert(s_alias, std::filesystem::u8path(filename)) != package->end();
}

static int loader_addPackage(const char* filename, lua_State* L) {
	std::string s_filename(filename);
	ShadyCore::Package::underlineToSlash(s_filename);

	std::shared_lock guard(packageMapLock);
	ShadyCore::PackageEx* package = reinterpret_cast<ShadyCore::PackageEx*>(packageMap[ShadyLua::ScriptMap[L]]);

	return (int)package->merge(std::filesystem::u8path(s_filename));
}

static bool loader_removeFile(const char* alias, lua_State* L) {
	std::string s_alias(alias);
	ShadyCore::Package::underlineToSlash(s_alias);

	std::shared_lock guard(packageMapLock);
	ShadyCore::PackageEx* package = reinterpret_cast<ShadyCore::PackageEx*>(packageMap[ShadyLua::ScriptMap[L]]);

	return package->erase(s_alias);
}

static bool loader_removePackage(int childId, lua_State* L) {
	auto child = reinterpret_cast<ShadyCore::Package*>(childId);
	std::shared_lock guard(packageMapLock);
	ShadyCore::PackageEx* package = reinterpret_cast<ShadyCore::PackageEx*>(packageMap[ShadyLua::ScriptMap[L]]);

	child = package->demerge(child);
	if (child) delete child;
	return child;
}

static int loader_underlineToSlash(lua_State* L) {
	std::string s_filename = luaL_checkstring(L, 1);
	ShadyCore::Package::underlineToSlash(s_filename);
	lua_pushstring(L, s_filename.c_str());
	return 1;
}

namespace {
	constexpr uint32_t treeMaxDepth = 64;

	// append or lookup directory node of the nested table
	luabridge::LuaRef treeDirNode(lua_State* L, std::map<std::string, luabridge::LuaRef, std::less<>>& dirs, std::string_view path) {
		auto found = dirs.find(path);
		if (found != dirs.end()) return found->second;

		size_t sep = path.find_last_of('/');
		size_t begin = sep == std::string_view::npos ? 0 : sep + 1;
		luabridge::LuaRef parent = sep == std::string_view::npos ? dirs.at("") : treeDirNode(L, dirs, path.substr(0, sep));

		luabridge::LuaRef node = luabridge::newTable(L);
		parent[std::string(path.substr(begin))] = node;
		dirs.emplace(std::string(path), node);
		return node;
	}

	luabridge::LuaRef pushTreeEntry(lua_State* L, const ShadyCore::Package::Tree::Entry& item, bool detailed, std::string_view prefix) {
		std::string_view base = item.name;
		if (item.isDir()) base = base.substr(0, base.size() - 1);
		size_t sep = base.find_last_of('/');
		if (sep != std::string_view::npos) { base = base.substr(sep + 1); }

		if (!detailed) return luabridge::LuaRef(L, std::string(base));

		std::string path;
		path.assign(prefix); path.append(item.name);

		luabridge::LuaRef entry = luabridge::newTable(L);
		entry["name"] = std::string(base);
		entry["path"] = std::move(path);
		entry["type"] = item.type;
		entry["size"] = item.size;
		if (item.extValue) {
			std::string ext;
			ShadyCore::FileType::appendExtValue(ext, item.extValue);
			entry["ext"] = std::move(ext);
		}
		return entry;
	}
}

int ShadyLua::GetFileTree(ShadyCore::Package* base, ShadyCore::Package* self, lua_State* L) {
	std::string dir = luaL_optstring(L, 1, "");
	ShadyCore::Package::underlineToSlash(dir);

	uint32_t maxDepth = treeMaxDepth;
	auto precType = lua_type(L, 2);
	if (precType != LUA_TNONE && precType != LUA_TNIL) {
		if (precType == LUA_TBOOLEAN) maxDepth = lua_toboolean(L, 2) ? treeMaxDepth : 1;
		else if (lua_isinteger(L, 2)) {
			lua_Integer depth = lua_tointeger(L, 2);
			if (depth <= 0) {
				return luaL_argerror(L, 2, lua_pushstring(L, "expected a positive integer as depth."));
			}
			maxDepth = depth < (lua_Integer)treeMaxDepth ? (uint32_t)depth : treeMaxDepth;
		}
		else return luaL_argerror(L, 2, lua_pushfstring(L, "boolean or integer expected, got %s.", lua_typename(L, precType)));
	}

	bool detailed = lua_toboolean(L, 3) != 0;

	ShadyCore::Package* target = self;
	if (!lua_isnoneornil(L, 4)) {
		std::string_view scope = luaL_checkstring(L, 4);
		if (scope == "shared") target = base;
		else if (scope != "local") return luaL_argerror(L, 4, lua_pushstring(L, "use \"shared\" or \"local\" for search scope."));
	}

	ShadyCore::Package::Tree::Result result;
	{ std::shared_lock<std::shared_mutex> guard(*target);
		const ShadyCore::Package::Tree& tree = target->fileTree();
		if (!tree.valid()) { Logger::Error("Failed to get tree, package tree missing."); return 0; }
		result = tree.query(dir, maxDepth);
	}

	if (!result.ok) { Logger::Error("Failed to get tree, target dir not found."); return 0; }

	std::string prefix;
	if (!result.path.empty()) { prefix = result.path; prefix.push_back('/'); }

	luabridge::LuaRef root = luabridge::newTable(L);
	std::map<std::string, luabridge::LuaRef, std::less<>> dirs;
	dirs.emplace("", root);

	for (auto& item : result.list) {
		std::string_view path = item.name;
		if (item.isDir()) {
			path = path.substr(0, path.size() - 1);
			treeDirNode(L, dirs, path);
			continue;
		}

		size_t sep = path.find_last_of('/');
		luabridge::LuaRef parent = treeDirNode(L, dirs, sep == std::string_view::npos ? std::string_view() : path.substr(0, sep));
		luabridge::LuaRef entry = pushTreeEntry(L, item, detailed, prefix);
		parent[parent.length() + 1] = entry; // append() would use this table as its own reference freelist
	}
	root.push(L);
	return 1;
}

static int loader_getFileTree(lua_State* L) {
	std::shared_lock guard(packageMapLock);
	auto found = packageMap.find(ShadyLua::ScriptMap[L]);
	if (found == packageMap.end() || !found->second) { Logger::Error("Failed to get tree, package not found."); return 0; }
	return ShadyLua::GetFileTree(found->second, found->second, L);
}

void ShadyLua::LualibLoader(lua_State* L, ShadyCore::PackageEx* package) {
	packageMap[ShadyLua::ScriptMap[L]] = package;
	initHook<LoaderHook>();

	getGlobalNamespace(L)
		.beginNamespace("loader")
			.addConstant("basePath", package->getBasePath().string())
			.addCFunction("addData", loader_addData)
			.addFunction("addResource", loader_addResource)
			.addFunction("addAlias", loader_addAlias)
			.addFunction("addFile", loader_addFile)
			.addFunction("addPackage", loader_addPackage)
			.addFunction("removeFile", loader_removeFile)
			.addFunction("removePackage", loader_removePackage)
			.addCFunction("underlineToSlash", loader_underlineToSlash)
			.addCFunction("getFileTree", loader_getFileTree)
		.endNamespace();
}