#pragma once
#include "baseentry.hpp"
#include "resource/readerwriter.hpp"

#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ShadyCore {
	class PackageEx;
	class Package : public std::shared_mutex {
		friend PackageEx;
	public:
		// cached directory tree of this package
		class Tree {
		public:
			struct Entry {
				static constexpr int16_t TYPE_DIR = -1;
				std::string name;      // base name in the tree, path relative to the queried directory in a result
				uint32_t    extValue;  // 0 for directories, or for names without an extension
				int16_t     type;      // FileType::Type, TYPE_DIR for directories
				uint32_t    size;

				inline bool isDir() const { return type == TYPE_DIR; }
			};
			// Flat, name-ascending view of a subtree, cut at maxDepth components below the
			// queried directory. Extension and type cuts belong to the caller.
			struct Result {
				bool ok = false;             // false: directory missing, or no tree
				std::string path;            // the queried directory as it is spelled in the tree
				std::vector<Entry> list;     // directory names end with '/', mixed with files
			};

			// '\\' -> '/', empty and '.' segments dropped, '..' pops the previous segment; returns how many '..' escaped the root.
			static int formatPath(std::string&);

			inline bool valid() const { return root != nullptr; }
			inline size_t fileCount() const { return count; }
			Result query(std::string_view dir, uint32_t maxDepth = ~0u) const;

		private:
			friend Package;
			friend PackageEx;

			// Names keep the case they were loaded with, lookups ignore it.
			struct ICaseLess {
				using is_transparent = void;
				bool operator()(const std::string_view& a, const std::string_view& b) const noexcept;
			};

			struct Node {
				std::map<std::string, Node, ICaseLess> dirs;
				std::vector<Entry> files;

				void clear() { dirs.clear(); files.clear(); }
				inline bool empty() const { return dirs.empty() && files.empty(); }
			};

			Tree() = default;
			Tree(const Tree&) = delete;
			Tree& operator=(const Tree&) = delete;

			inline void create() {
				if (!root) { root = std::make_unique<Node>(); pathCache.push_back(root.get()); }
			}
			inline void discard() { root.reset(); pathCache.clear(); lastDir.clear(); }
			inline void clear() { if (root) root->clear(); invalidate(); count = 0; }

			void add(std::string_view fullPath, FileType::Type type, uint32_t size);
			void addDir(std::string_view dir);   // a directory that holds no entries of its own
			void remove(std::string_view fullPath, FileType::Type type);
			void mergeFrom(const Tree& child);   // copies only what the map merge actually transferred
			void sort();                         // once per load, keeps the cached names ordered
			const Node* find(std::string_view dir, std::string* canonical = nullptr) const;

			// fast path for loads
			Node& descend(std::string_view dir);
			inline void invalidate() { pathCache.clear(); if (root) pathCache.push_back(root.get()); lastDir.clear(); }

			void copyNode(Node& dst, const Node& src);
			static bool iEquals(const std::string_view&, const std::string_view&);
			static inline bool entryLess(const Entry& a, const Entry& b) {
				bool dirA = a.isDir(), dirB = b.isDir();
				if (dirA != dirB) return dirA;
				return ICaseLess()(a.name, b.name);
			}
			static void sortNode(Node& node);
			static void collectNode(const Node& node, std::string& prefix, Result& out,
					uint32_t depth, uint32_t maxDepth);

			std::unique_ptr<Node> root;
			size_t count = 0;
			std::vector<Node*> pathCache;
			std::string lastDir;
		};

	protected:
		class Key {
		public:
			const std::string_view name;
			const FileType fileType;

			Key(const Key&) = delete;
			Key(Key&&) = delete;
			Key(const std::string_view&);
			Key(const std::string_view&, FileType::Type type);
			inline ~Key() { delete[] name.data(); }

			// buffer still holds the whole normalized path
			inline std::string_view fullName() const { return std::string_view(name.data()); }

			struct hash {
				inline std::size_t operator()(const Key& v) const noexcept {
					return std::hash<std::string_view>()(v.name) ^ std::hash<short>()(v.fileType.type);
				}
			};

			inline bool operator==(const Key& o) const { return name == o.name && fileType.type == o.fileType.type; }
			inline bool operator!=(const Key& o) const { return name != o.name || fileType.type != o.fileType.type; }
		};

		using MapType = std::unordered_map<Key, BasePackageEntry*, Key::hash>;
		// --- DATA ---
		MapType entries;
		const std::filesystem::path basePath;

		// folder tree cache, updated by insert/alias, copied on merge
		Tree tree;

		static inline struct default_constructor_t { default_constructor_t() = default; } default_constructor;
		inline Package(default_constructor_t, const std::filesystem::path& basePath) : basePath(basePath) {}

		void loadData(const std::filesystem::path&, const std::string& = "");
		void loadDir(const std::filesystem::path&, const std::filesystem::path&);
		void loadZip(const std::filesystem::path&, const std::string& = "");
		void saveData(const std::filesystem::path&);
		void saveDir(const std::filesystem::path&);
		void saveZip(const std::filesystem::path&);

	public:
		class iterator : public MapType::iterator {
		public:
			inline iterator() : MapType::iterator() {}
			inline iterator(const MapType::iterator& i) : MapType::iterator(i) {}
			inline const std::string_view& name() const { return operator*().first.name; }
			inline BasePackageEntry& entry() const { return *operator*().second; }
			FileType fileType() const;
			inline std::istream& open() const { return operator*().second->open(); }
			inline void close(std::istream& s) const { return operator*().second->close(s); }
		};

		Package(const std::filesystem::path& basePath, const std::filesystem::path& root);
		inline Package(const std::filesystem::path& basePath) : Package(basePath, basePath) {}
		virtual ~Package();

		inline iterator begin() { return entries.begin(); }
		inline iterator end() { return entries.end(); }
		inline iterator find(const std::string_view& name) { return entries.find(name); }
		inline iterator find(const std::string_view& name, FileType::Type type)
			{ Key k(name, type); return entries.find(k); }
		inline size_t size() const { return entries.size(); }
		inline bool empty() const { return entries.empty(); }
		inline const std::filesystem::path& getBasePath() { return basePath; }

		iterator insert(const std::string_view& name, BasePackageEntry* entry);
		//iterator rename(iterator i, const std::string_view& name);
		iterator alias(const std::string_view& name, BasePackageEntry& entry);

		enum Mode { DATA_MODE, ZIP_MODE, DIR_MODE };
		void save(const std::filesystem::path&, Mode);
		// folds the name first, then rewrites the legacy '_' spelling; false: a '..' leaves the root
		static bool underlineToSlash(std::string&);

		// --- File tree ---
		// Read-only: the caller must already hold this package's shared_lock or unique_lock.
		// A Tree::Node* is invalid once that lock is released; a Tree::Result holds copies and
		// may outlive it.
		inline const Tree& fileTree() const { return tree; }
	};

	class PackageEx : public Package {
	protected:
		std::vector<Package*> groups;
		bool useBasePathAsRoot;

	public:
		inline PackageEx(const std::filesystem::path& basePath = std::filesystem::current_path(), bool useBasePathAsRoot = false)
			: Package(default_constructor, basePath), useBasePathAsRoot(useBasePathAsRoot) {}
		virtual ~PackageEx();

		Package* merge(Package* package);
		Package* demerge(Package* package);
		void erase(Package* package);
		Package* merge(const std::filesystem::path& filename);

		using Package::insert;
		iterator insert(const std::filesystem::path& filename);
		iterator insert(const std::string_view& name, const std::filesystem::path& filename);
		iterator insert(const std::string_view& name, std::istream& data); // uses temporary file

		//iterator erase(iterator i);                   // TODO requires complexes locks
		bool erase(const std::string_view& name);
		void clear();

		template<class Iterator>
		void reorder(const Iterator begin, const Iterator end) {
			for (Iterator i = begin; i != end; ++i) demerge(*i);
			for (Iterator i = begin; i != end; ++i) merge(*i);
		}
	};
}
