/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.
Modified by FastUSVFS contributors (2026): intrusive NodePtrT, SortedNodeVec, ASCII CILess, findNodeView.

This file is part of usvfs.

usvfs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

usvfs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with usvfs. If not, see <http://www.gnu.org/licenses/>.
*/
#pragma once

#include "exceptionex.h"
#include "logging.h"
#include "shared_memory.h"
#include "stringutils.h"
#include "wildcard.h"
#include <algorithm>
#include <atomic>
#include <boost/container/vector.hpp>

// simplify unit tests by allowing access to private members
#ifndef PRIVATE
#define PRIVATE private
#endif  // PRIVATE

namespace usvfs::shared
{

template <typename T, typename U>
struct SHMDataCreator
{
  static T create(const U& source, const VoidAllocatorT& allocator)
  {
    return T(source, allocator);
  }
};

template <typename T, typename U>
T createData(const U& source, const VoidAllocatorT& allocator)
{
  return SHMDataCreator<T, U>::create(source, allocator);
}

template <typename T>
T createDataEmpty(const VoidAllocatorT& allocator);

template <typename T>
void dataAssign(T& destination, const T& source);

template <typename T>
void dataAssignView(T& destination, std::string_view source);

// crappy little workaround for fs::path iterating over path separators
fs::path::iterator nextIter(const fs::path::iterator& iter,
                            const fs::path::iterator& end);

void advanceIter(fs::path::iterator& iter, const fs::path::iterator& end);

// decomposes a path into its components
//
class DecomposablePath
{
public:
  explicit DecomposablePath(std::string s) : m_s(std::move(s)), m_begin(0), m_end(0)
  {
    m_end = nextSeparator(m_begin);
  }

  // move to the next component, returns false when there are no more components
  //
  bool next()
  {
    for (;;) {
      if (m_end >= m_s.size()) {
        // done
        m_begin = m_end;
        return false;
      }

      // move begin to one past the last separator found
      m_begin = m_end + 1;

      // find the next separator
      m_end = nextSeparator(m_begin);

      // check for components that should be ignored:
      //  - empty, happens when the path ends with a separator
      //  - slashes, happens with consecutive separators
      //  - dot, unnecessary
      const auto c = current();
      if (!c.empty() && c != "\\" && c != "/" && c != ".") {
        return true;
      }
    }
  }

  // checks if next() would return false
  //
  bool peekNext() const
  {
    auto copy = *this;
    return copy.next();
  }

  // the current component, empty when next() returned false
  //
  std::string_view current() const { return {m_s.data() + m_begin, m_end - m_begin}; }

private:
  const std::string m_s;
  std::size_t m_begin, m_end;

  // finds the next path separator
  //
  std::size_t nextSeparator(std::size_t from) const
  {
    while (from < m_s.size()) {
      if (m_s[from] == '/' || m_s[from] == '\\') {
        break;
      }

      ++from;
    }

    return from;
  }
};

namespace bi  = boost::interprocess;
namespace bmi = boost::multi_index;

typedef uint8_t TreeFlags;

static const TreeFlags FLAG_DIRECTORY     = 0x01;
static const TreeFlags FLAG_DUMMY         = 0x02;
static const TreeFlags FLAG_FIRSTUSERFLAG = 0x10;
static const TreeFlags FLAG_BULK_OWNED    = 0x80;

struct MissingThrowT
{};
static const MissingThrowT MissingThrow = MissingThrowT();

template <typename NodeDataT>
class TreeContainer;

template <typename T1, typename T2, typename Alloc>
struct mutable_pair
{
  typedef T1 first_type;
  typedef T2 second_type;

  mutable_pair(Alloc alloc) : first(T1(alloc)), second(T2(alloc)) {}

  mutable_pair(const T1& f, const T2& s) : first(f), second(s) {}

  mutable_pair(T1&& f, T2&& s) : first(std::move(f)), second(std::move(s)) {}

  mutable_pair(const std::pair<T1, T2>& p) : first(p.first), second(p.second) {}

  T1 first;
  mutable T2 second;
};

template <typename Key, typename T, typename Compare, typename Allocator,
          typename Element = mutable_pair<Key, T, Allocator>>
using mimap = bmi::multi_index_container<
    Element,
    bmi::indexed_by<
        bmi::ordered_unique<bmi::member<Element, Key, &Element::first>, Compare>>,
    typename Allocator::template rebind<Element>::other>;

/**
 * a representation of a directory tree in memory.
 * This class is designed to be stored in shared memory.
 */
template <typename NodeDataT>
class DirectoryTree
{
  template <typename T>
  friend class TreeContainer;

public:
  struct CILess
  {
    template <typename U, typename V>
    bool operator()(const U& lhs, const V& rhs) const
    {
      const size_t lhsLength = getLength(lhs);
      const size_t rhsLength = getLength(rhs);
      const auto* a          = reinterpret_cast<const unsigned char*>(getCharPtr(lhs));
      const auto* b          = reinterpret_cast<const unsigned char*>(getCharPtr(rhs));
      const size_t n         = std::min(lhsLength, rhsLength);

      for (size_t i = 0; i < n; ++i) {
        unsigned char ca = a[i];
        unsigned char cb = b[i];
        if (ca == cb) {
          continue;
        }
        if ((ca | cb) >= 0x80) {
          const auto r = _strnicmp(reinterpret_cast<const char*>(a + i),
                                   reinterpret_cast<const char*>(b + i), n - i);
          if (r == 0) {
            return lhsLength < rhsLength;
          }
          return (r < 0);
        }
        if (ca >= 'A' && ca <= 'Z') {
          ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
          cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        }
        if (ca != cb) {
          return ca < cb;
        }
      }

      return lhsLength < rhsLength;
    }

  private:
    const char* getCharPtr(const StringT& s) const { return s.c_str(); }

    const char* getCharPtr(const ShmStr& s) const { return s.c_str(); }

    const char* getCharPtr(const std::string& s) const { return s.c_str(); }

    const char* getCharPtr(const char* s) const { return s; }

    const char* getCharPtr(std::string_view s) const { return s.data(); }

    size_t getLength(const StringT& s) const { return s.size(); }

    size_t getLength(const ShmStr& s) const { return s.size(); }

    size_t getLength(const std::string& s) const { return s.size(); }

    size_t getLength(const char* s) const { return strlen(s); }

    size_t getLength(std::string_view s) const { return s.size(); }
  };

  typedef DirectoryTree<NodeDataT> NodeT;
  typedef bi::deleter<NodeT, SegmentManagerT> DeleterT;
  typedef NodeDataT DataT;

  // Zero-control-block intrusive shared pointer in SHM (eliminates 570k+ SHM control-block mallocs).
  class NodePtrT
  {
  public:
    NodePtrT() noexcept : m_Ptr(nullptr) {}
    NodePtrT(std::nullptr_t) noexcept : m_Ptr(nullptr) {}
    explicit NodePtrT(NodeT* p) noexcept : m_Ptr(p)
    {
      if (p) {
        p->addRef();
      }
    }
    static NodePtrT adoptRef(NodeT* p) noexcept
    {
      NodePtrT r;
      r.m_Ptr = p;
      return r;
    }
    NodePtrT(const NodePtrT& o) noexcept : m_Ptr(o.m_Ptr)
    {
      if (NodeT* p = m_Ptr.get()) {
        p->addRef();
      }
    }
    NodePtrT(NodePtrT&& o) noexcept : m_Ptr(o.m_Ptr) { o.m_Ptr = nullptr; }
    ~NodePtrT()
    {
      if (NodeT* p = m_Ptr.get()) {
        p->releaseRef();
      }
    }
    NodePtrT& operator=(const NodePtrT& o) noexcept
    {
      if (this != &o) {
        NodeT* np = o.m_Ptr.get();
        if (np)
          np->addRef();
        NodeT* op = m_Ptr.get();
        m_Ptr     = o.m_Ptr;
        if (op)
          op->releaseRef();
      }
      return *this;
    }
    NodePtrT& operator=(NodePtrT&& o) noexcept
    {
      if (this != &o) {
        NodeT* op = m_Ptr.get();
        m_Ptr     = o.m_Ptr;
        o.m_Ptr   = nullptr;
        if (op)
          op->releaseRef();
      }
      return *this;
    }
    NodePtrT& operator=(std::nullptr_t) noexcept
    {
      reset();
      return *this;
    }
    void reset() noexcept
    {
      NodeT* op = m_Ptr.get();
      m_Ptr     = nullptr;
      if (op)
        op->releaseRef();
    }
    OffsetPtrT<NodeT> get() const noexcept { return m_Ptr; }
    NodeT* operator->() const noexcept { return m_Ptr.get(); }
    NodeT& operator*() const noexcept { return *m_Ptr.get(); }
    explicit operator bool() const noexcept { return m_Ptr.get() != nullptr; }
    bool operator==(const NodePtrT& o) const noexcept { return m_Ptr == o.m_Ptr; }
    bool operator==(std::nullptr_t) const noexcept { return m_Ptr.get() == nullptr; }
    friend bool operator==(std::nullptr_t, const NodePtrT& p) noexcept
    {
      return p.m_Ptr.get() == nullptr;
    }

  private:
    OffsetPtrT<NodeT> m_Ptr;
  };
  static_assert(sizeof(NodePtrT) == 8, "NodePtrT must be 8 bytes on x86 and x64");

  class WeakPtrT
  {
  public:
    WeakPtrT() noexcept : m_Ptr(nullptr) {}
    WeakPtrT(const NodePtrT& p) noexcept : m_Ptr(p.get()) {}
    WeakPtrT(const WeakPtrT&) noexcept            = default;
    WeakPtrT& operator=(const WeakPtrT&) noexcept = default;
    NodePtrT lock() const noexcept
    {
      NodeT* p = m_Ptr.get();
      if (!p) {
        return NodePtrT();
      }
      std::uint32_t cur = p->m_RefCount.load(std::memory_order_acquire);
      while (cur != 0) {
        if (p->m_RefCount.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
          return NodePtrT::adoptRef(p);
        }
      }
      return NodePtrT();
    }
    NodeT* raw() const noexcept { return m_Ptr.get(); }

  private:
    OffsetPtrT<NodeT> m_Ptr;
  };
  static_assert(sizeof(WeakPtrT) == 8, "WeakPtrT must be 8 bytes on x86 and x64");

  struct NodeEntry
  {
    mutable NodePtrT second;
    NodeEntry() noexcept = default;
    explicit NodeEntry(const NodePtrT& p) noexcept : second(p) {}
    explicit NodeEntry(NodePtrT&& p) noexcept : second(std::move(p)) {}
    const ShmStr& nameKey() const noexcept { return second->m_Name; }
  };
  static_assert(sizeof(NodeEntry) == 8, "NodeEntry must be 8 bytes on x86 and x64");

  typedef bi::allocator<NodeEntry, SegmentManagerT> NodeEntryAllocatorT;

  // Sorted contiguous vector in SHM: supports zero-malloc BulkEntrySlab backing during
  // initial bulk emission and transparently promotes to bc::vector on any later mutation.
  class SortedNodeVec
  {
  public:
    using VecT           = bc::vector<NodeEntry, NodeEntryAllocatorT>;
    using iterator       = NodeEntry*;
    using const_iterator = const NodeEntry*;

    explicit SortedNodeVec(const VoidAllocatorT& alloc)
        : m_Vec(NodeEntryAllocatorT(alloc.get_segment_manager())), m_BulkData(nullptr),
          m_BulkSize(0), m_BulkCap(0)
    {}

    SortedNodeVec(const SortedNodeVec&)            = delete;
    SortedNodeVec& operator=(const SortedNodeVec&) = delete;
    SortedNodeVec(SortedNodeVec&&)                 = delete;
    SortedNodeVec& operator=(SortedNodeVec&&)      = delete;

    ~SortedNodeVec() { clear(); }

    iterator begin() noexcept
    {
      return m_BulkData ? m_BulkData.get() : (m_Vec.empty() ? nullptr : &m_Vec[0]);
    }
    iterator end() noexcept
    {
      return m_BulkData ? (m_BulkData.get() + m_BulkSize)
                        : (m_Vec.empty() ? nullptr : (&m_Vec[0] + m_Vec.size()));
    }
    const_iterator begin() const noexcept
    {
      return m_BulkData ? m_BulkData.get() : (m_Vec.empty() ? nullptr : &m_Vec[0]);
    }
    const_iterator end() const noexcept
    {
      return m_BulkData ? (m_BulkData.get() + m_BulkSize)
                        : (m_Vec.empty() ? nullptr : (&m_Vec[0] + m_Vec.size()));
    }
    size_t size() const noexcept { return m_BulkData ? m_BulkSize : m_Vec.size(); }
    bool empty() const noexcept { return size() == 0; }
    void reserve(size_t n)
    {
      if (m_BulkData) {
        if (n <= m_BulkCap)
          return;
        promoteToVec(n);
      } else {
        m_Vec.reserve(n);
      }
    }
    void reserveBulk(NodeEntry* slabPtr, size_t cap) noexcept
    {
      if (!m_BulkData && m_Vec.empty() && slabPtr && cap > 0 && cap <= 0xFFFFFFFFu) {
        m_BulkData = slabPtr;
        m_BulkSize = 0;
        m_BulkCap  = static_cast<std::uint32_t>(cap);
      }
    }
    void clear()
    {
      if (m_BulkData) {
        NodeEntry* p = m_BulkData.get();
        for (std::uint32_t i = 0; i < m_BulkSize; ++i) {
          if (p[i].second) {
            p[i].second->m_Parent = WeakPtrT();
          }
          p[i].~NodeEntry();
        }
        m_BulkData = nullptr;
        m_BulkSize = 0;
        m_BulkCap  = 0;
      }
      for (auto& e : m_Vec) {
        if (e.second) {
          e.second->m_Parent = WeakPtrT();
        }
      }
      m_Vec.clear();
    }
    iterator erase(iterator it)
    {
      const std::ptrdiff_t idx = it - begin();
      if (it != end() && it->second) {
        it->second->m_Parent = WeakPtrT();
      }
      if (m_BulkData) {
        promoteToVec(m_BulkSize);
      }
      auto res = m_Vec.erase(m_Vec.begin() + idx);
      return m_Vec.empty() ? nullptr : (&m_Vec[0] + (res - m_Vec.begin()));
    }

    template <typename KeyT>
    iterator lower_bound(const KeyT& key)
    {
      CILess cmp{};
      return std::lower_bound(begin(), end(), key,
                              [&](const NodeEntry& e, const KeyT& k) {
                                return cmp(e.nameKey(), k);
                              });
    }

    template <typename KeyT>
    const_iterator lower_bound(const KeyT& key) const
    {
      CILess cmp{};
      return std::lower_bound(begin(), end(), key,
                              [&](const NodeEntry& e, const KeyT& k) {
                                return cmp(e.nameKey(), k);
                              });
    }

    template <typename KeyT>
    iterator find(const KeyT& key)
    {
      auto it = lower_bound(key);
      if (it != end() && !CILess{}(key, it->nameKey())) {
        return it;
      }
      return end();
    }

    template <typename KeyT>
    const_iterator find(const KeyT& key) const
    {
      auto it = lower_bound(key);
      if (it != end() && !CILess{}(key, it->nameKey())) {
        return it;
      }
      return end();
    }

    template <typename KeyT>
    std::pair<iterator, bool> emplace(const KeyT& key, const NodePtrT& val)
    {
      auto it = lower_bound(key);
      if (it != end() && !CILess{}(key, it->nameKey())) {
        return {it, false};
      }
      const std::ptrdiff_t idx = it - begin();
      if (m_BulkData) {
        promoteToVec(m_BulkSize + 1);
      }
      auto res = m_Vec.emplace(m_Vec.begin() + idx, val);
      return {&m_Vec[0] + (res - m_Vec.begin()), true};
    }

    iterator emplace_hint(iterator hint, NodePtrT&& val)
    {
      if (hint == end() &&
          (empty() || CILess{}((end() - 1)->nameKey(), val->m_Name))) {
        appendSorted(std::move(val));
        return end() - 1;
      }
      auto it = lower_bound(val->m_Name);
      if (it != end() && !CILess{}(val->m_Name, it->nameKey())) {
        return it;
      }
      const std::ptrdiff_t idx = it - begin();
      if (m_BulkData) {
        promoteToVec(m_BulkSize + 1);
      }
      auto res = m_Vec.emplace(m_Vec.begin() + idx, std::move(val));
      return &m_Vec[0] + (res - m_Vec.begin());
    }

    void appendSorted(NodePtrT&& val)
    {
      if (m_BulkData) {
        if (m_BulkSize < m_BulkCap) {
          ::new (&m_BulkData.get()[m_BulkSize++]) NodeEntry(std::move(val));
          return;
        }
        promoteToVec(m_BulkSize + 1);
      }
      m_Vec.emplace_back(std::move(val));
    }

  private:
    void promoteToVec(size_t reserveCap)
    {
      NodeEntry* p = m_BulkData.get();
      m_Vec.reserve(std::max<size_t>(reserveCap, m_BulkSize));
      for (std::uint32_t i = 0; i < m_BulkSize; ++i) {
        m_Vec.emplace_back(std::move(p[i]));
        p[i].~NodeEntry();
      }
      m_BulkData = nullptr;
      m_BulkSize = 0;
      m_BulkCap  = 0;
    }

    VecT m_Vec;
    OffsetPtrT<NodeEntry> m_BulkData;
    std::uint32_t m_BulkSize;
    std::uint32_t m_BulkCap;
  };
  static_assert(sizeof(SortedNodeVec) == 40,
                "SortedNodeVec must be 40 bytes on both x86 and x64");
  static_assert(alignof(SortedNodeVec) == 8,
                "SortedNodeVec must be 8-byte aligned on both x86 and x64");

  typedef SortedNodeVec NodeMapT;
  typedef typename NodeMapT::iterator file_iterator;
  typedef typename NodeMapT::const_iterator const_file_iterator;

  typedef std::function<void(const NodePtrT&)> VisitorFunction;

  DirectoryTree()                       = delete;
  DirectoryTree(const NodeT& reference) = delete;
  DirectoryTree(NodeT&& reference)      = delete;
  NodeT& operator=(NodeT reference)     = delete;

  /**
   * @brief construct a new node to be inserted in an existing tree
   **/
  DirectoryTree(std::string_view name, TreeFlags flags, const NodePtrT& parent,
                const NodeDataT& data, const VoidAllocatorT& allocator)
      : m_Flags(flags), m_RefCount(0), m_Parent(parent),
        m_Name(name.data(), name.size(), allocator), m_Data(data), m_Nodes(allocator)
  {}

  DirectoryTree(std::string_view name, TreeFlags flags, const NodePtrT& parent,
                NodeDataT&& data, const VoidAllocatorT& allocator)
      : m_Flags(flags), m_RefCount(0), m_Parent(parent),
        m_Name(name.data(), name.size(), allocator), m_Data(std::move(data)),
        m_Nodes(allocator)
  {}

  DirectoryTree(char* bulkNameBuf, std::string_view name, TreeFlags flags,
                const NodePtrT& parent, NodeDataT&& data, const VoidAllocatorT& allocator)
      : m_Flags(flags), m_RefCount(0), m_Parent(parent),
        m_Name(bulkNameBuf, name, allocator.get_segment_manager()),
        m_Data(std::move(data)), m_Nodes(allocator)
  {}

  ~DirectoryTree() { m_Nodes.clear(); }

  void addRef() noexcept { m_RefCount.fetch_add(1, std::memory_order_relaxed); }

  void releaseRef() noexcept
  {
    if (m_RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      if ((m_Flags & FLAG_BULK_OWNED) != 0) {
        this->~DirectoryTree();
      } else {
        auto* mgr = m_Name.get_segment_manager();
        mgr->destroy_ptr(this);
      }
    }
  }

  SegmentManagerT* segmentManager() const noexcept { return m_Name.get_segment_manager(); }

  void reserveNodes(size_t n) { m_Nodes.reserve(n); }
  void reserveNodesBulk(NodeEntry* slabPtr, size_t n) noexcept
  {
    m_Nodes.reserveBulk(slabPtr, n);
  }

  /**
   * @return parent node
   */
  NodePtrT parent() const { return m_Parent.lock(); }

  /**
   * @return the full path to the node
   */
  fs::path path() const
  {
    if (m_Parent.lock().get() == nullptr) {
      if (m_Name.size() == 0) {
        return fs::path();
      } else {
        return fs::path(m_Name.c_str()) / "\\";
      }
    } else {
      return m_Parent.lock()->path() / m_Name.c_str();
    }
  }

  /**
   * @return data connected to this node
   **/
  const NodeDataT& data() const { return m_Data; }
  NodeDataT& mutableData() { return m_Data; }

  /**
   * @return name of this node
   */
  std::string name() const { return m_Name.c_str(); }

  /**
   * @brief setFlag change a flag for this node
   * @param enabled new state for the specified flag
   */
  void setFlag(TreeFlags flag, bool enabled = true)
  {
    m_Flags = enabled ? m_Flags | flag : m_Flags & ~flag;
  }

  /**
   * @return true if the specified flag is set, false otherwise
   */
  bool hasFlag(TreeFlags flag) const { return (m_Flags & flag) != 0; }

  /**
   * @return true if this node is a directory, false if it's a regular file
   */
  bool isDirectory() const { return hasFlag(FLAG_DIRECTORY); }

  /**
   * @return the number of subnodes (directly) below this one
   */
  size_t numNodes() const { return m_Nodes.size(); }

  /**
   * @return number of nodes in this (sub-)tree including this one
   */
  size_t numNodesRecursive() const
  {
    size_t result = numNodes() + 1;

    for (const auto& node : m_Nodes) {
      result += node.second->numNodesRecursive();
    }

    return result;
  }

  /**
   * @brief find a node by its path
   * @param path the path to look up
   * @return a pointer to the node or a null ptr
   */
  NodePtrT findNode(const fs::path& path)
  {
    fs::path::iterator iter = path.begin();
    return findNode(path, iter);
  }

  /**
   * @brief zero-allocation path lookup using string_view components (skips boost::filesystem::path)
   * @param path canonical UTF-8 path like "E:\\foo\\bar.esp"
   * @param parentIsDirOut optional output set to true if the immediate parent exists as a directory
   */
  NodePtrT findNodeView(std::string_view path, bool* parentIsDirOut = nullptr) const
  {
    if (parentIsDirOut) {
      *parentIsDirOut = false;
    }
    const NodeT* cur      = this;
    NodePtrT curPtr;
    std::size_t pos       = 0;
    const std::size_t len = path.size();

    auto nextComp = [&](std::size_t& p, std::string_view& comp) -> bool {
      while (p < len) {
        while (p < len && (path[p] == '\\' || path[p] == '/')) {
          ++p;
        }
        if (p >= len) {
          return false;
        }
        const std::size_t start = p;
        while (p < len && path[p] != '\\' && path[p] != '/') {
          ++p;
        }
        comp = path.substr(start, p - start);
        if (!comp.empty() && comp != ".") {
          return true;
        }
      }
      return false;
    };

    std::string_view comp;
    if (!nextComp(pos, comp)) {
      return NodePtrT();
    }

    for (;;) {
      std::string_view peekComp;
      std::size_t peekPos = pos;
      const bool hasMore  = nextComp(peekPos, peekComp);

      auto it = cur->m_Nodes.find(comp);
      if (it == cur->m_Nodes.end()) {
        if (!hasMore && parentIsDirOut && cur != this && cur->isDirectory()) {
          *parentIsDirOut = true;
        }
        return NodePtrT();
      }
      if (!hasMore) {
        if (parentIsDirOut && cur != this && cur->isDirectory()) {
          *parentIsDirOut = true;
        }
        return it->second;
      }
      curPtr = it->second;
      cur    = curPtr.get().get();
      pos    = peekPos;
      comp   = peekComp;
    }
  }

  /**
   * @brief find a node by its path
   * @param path the path to look up
   * @return a pointer to the node or a null ptr
   */
  const NodePtrT findNode(const fs::path& path) const
  {
    fs::path::iterator iter = path.begin();
    return findNode(path, iter);
  }

  /**
   * @brief visit the nodes along the specified path (in order) calling the visitor for
   * each
   * @param path the path to visit
   * @param visitor a function called for each node
   */
  void visitPath(const fs::path& path, const VisitorFunction& visitor) const
  {
    fs::path::iterator iter = path.begin();
    visitPath(path, iter, visitor);
  }

  /**
   * @brief retrieve a node by the specified name
   * @param name name of the node
   * @return the node found or an empty pointer if no such node was found
   */
  NodePtrT node(std::string_view name, MissingThrowT) const
  {
    auto iter = m_Nodes.find(name);

    if (iter != m_Nodes.end()) {
      return iter->second;
    } else {
      USVFS_THROW_EXCEPTION(node_missing_error());
    }
  }

  /**
   * @brief retrieve a node by the specified name
   * @param name name of the node
   * @return the node found or an empty pointer if no such node was found
   */
  NodePtrT node(std::string_view name)
  {
    auto iter = m_Nodes.find(name);

    if (iter != m_Nodes.end()) {
      return iter->second;
    } else {
      return NodePtrT();
    }
  }

  /**
   * @brief retrieve a node by the specified name
   * @param name name of the node
   * @return the node found or an empty pointer if no such node was found
   */
  const NodePtrT node(std::string_view name, MissingThrowT)
  {
    auto iter = m_Nodes.find(name);

    if (iter != m_Nodes.end()) {
      return iter->second;
    } else {
      USVFS_THROW_EXCEPTION(node_missing_error());
    }
  }

  /**
   * @brief retrieve a node by the specified name
   * @param name name of the node
   * @return the node found or an empty pointer if no such node was found
   */
  const NodePtrT node(std::string_view name) const
  {
    auto iter = m_Nodes.find(name);

    if (iter != m_Nodes.end()) {
      return iter->second;
    } else {
      return NodePtrT();
    }
  }

  /**
   * @brief test if a node by the specified name exists
   * @param name name of the node
   * @return true if the node exists, false otherwise
   */
  bool exists(std::string_view name) const
  {
    return m_Nodes.find(name) != m_Nodes.end();
  }

  /**
   * @brief find all matches for a pattern
   * @param pattern the pattern to look for
   * @return a vector of the found nodes
   */
  std::vector<NodePtrT> find(const std::string& pattern) const
  {
    // determine if there is a prefix in the pattern that indicates a specific
    // directory.
    size_t fixedPart = pattern.find_first_of("*?");

    if (fixedPart == 0)
      fixedPart = std::string::npos;
    if (fixedPart != std::string::npos)
      fixedPart = pattern.find_last_of(R"(\/)", fixedPart);

    std::vector<NodePtrT> result;

    if (fixedPart != std::string::npos) {
      // if there is a prefix, search for the node representing that path and
      // search only on that
      NodePtrT node = findNode(fs::path(pattern.substr(0, fixedPart)));
      if (node.get() != nullptr) {
        node->findLocal(result, pattern.substr(fixedPart + 1));
      }
    } else {
      findLocal(result, pattern);
    }

    return result;
  }

  /**
   * @return an iterator to the first leaf
   **/
  file_iterator filesBegin() { return m_Nodes.begin(); }

  /**
   * @return a const iterator to the first leaf
   **/
  const_file_iterator filesBegin() const { return m_Nodes.begin(); }

  /**
   * @return an iterator one past the last leaf
   **/
  file_iterator filesEnd() { return m_Nodes.end(); }

  /**
   * @return a const iterator one past the last leaf
   **/
  const_file_iterator filesEnd() const { return m_Nodes.end(); }

  /**
   * @brief erase the leaf at the specified iterator
   * @return an iterator to the following file
   **/
  file_iterator erase(file_iterator iter) { return m_Nodes.erase(iter); }

  /**
   * @brief clear all nodes
   */
  void clear() { m_Nodes.clear(); }

  void removeFromTree()
  {
    if (auto par = parent()) {
      spdlog::get("usvfs")->info("remove from tree {}", m_Name.c_str());
      auto self = par->m_Nodes.find(m_Name.c_str());
      if (self != par->m_Nodes.end()) {
        par->erase(self);
      } else {
        // trying to remove a node that does not exist, most likely because it was
        // already removed in a lower level call. this is known to happen when MoveFile
        // has the MOVEFILE_COPY_ALLOWED flag and moving a mapped file.
        spdlog::get("usvfs")->warn("Failed to remove inexisting node from tree: {}",
                                   m_Name.c_str());
      }
    }
  }

  PRIVATE : template <typename KeyT>
  void set(const KeyT& key, const NodePtrT& value)
  {
    auto res = m_Nodes.emplace(key, value);
    if (!res.second) {
      res.first->second = value;
    }
  }

  WeakPtrT findRoot() const
  {
    if (m_Parent.lock().get() == nullptr) {
      return m_Self;
    } else {
      return m_Parent.lock()->findRoot();
    }
  }

  NodePtrT findNode(const fs::path& name, fs::path::iterator& iter)
  {
    std::string l = iter->string();
    auto subNode  = m_Nodes.find(iter->string());
    advanceIter(iter, name.end());

    if (iter == name.end()) {
      // last name component, should be a local node
      if (subNode != m_Nodes.end()) {
        return subNode->second;
      } else {
        return NodePtrT();
      }
    } else {
      if (subNode != m_Nodes.end()) {
        return subNode->second->findNode(name, iter);
      } else {
        return NodePtrT();
      }
    }
  }

  const NodePtrT findNode(const fs::path& name, fs::path::iterator& iter) const
  {
    auto subNode = m_Nodes.find(iter->string());
    advanceIter(iter, name.end());

    if (iter == name.end()) {
      // last name component, should be a local node
      if (subNode != m_Nodes.end()) {
        return subNode->second;
      } else {
        return NodePtrT();
      }
    } else {
      if (subNode != m_Nodes.end()) {
        return subNode->second->findNode(name, iter);
      } else {
        return NodePtrT();
      }
    }
  }

  void visitPath(const fs::path& path, fs::path::iterator& iter,
                 const VisitorFunction& visitor) const
  {
    auto subNode = m_Nodes.find(iter->string());

    if (subNode != m_Nodes.end()) {
      visitor(subNode->second);
      advanceIter(iter, path.end());
      if (iter != path.end()) {
        subNode->second->visitPath(path, iter, visitor);
      }
    }
  }

  void findLocal(std::vector<NodePtrT>& output, const std::string& pattern) const
  {
    for (auto iter = m_Nodes.begin(); iter != m_Nodes.end(); ++iter) {
      LPCSTR remainder = nullptr;

      if (pattern.size() > 1 && (pattern[0] == '*') &&
          ((pattern[1] == '/') || (pattern[1] == '\\')) &&
          iter->second->isDirectory()) {
        // the star may represent a directory (one directory level, not
        // multiple!), search in subdirectory
        iter->second->findLocal(output, pattern.substr(1));
      } else if ((remainder = wildcard::PartialMatch(iter->second->name().c_str(),
                                                     pattern.c_str())) != nullptr) {
        if ((*remainder == '\0') || (strcmp(remainder, "*") == 0)) {
          NodePtrT node = iter->second;
          output.push_back(node);
        }

        if (iter->second->isDirectory()) {
          iter->second->findLocal(output, remainder);
        }
      }
    }
  }

  PRIVATE : TreeFlags m_Flags;
  std::atomic<std::uint32_t> m_RefCount;

  WeakPtrT m_Parent;
  WeakPtrT m_Self;

  ShmStr m_Name;
  NodeDataT m_Data;

  NodeMapT m_Nodes;
};

template <typename NodeDataT>
void dumpTree(std::ostream& stream, const DirectoryTree<NodeDataT>& tree, int level = 0)
{
  stream << std::string(level, ' ') << tree.name() << " -> " << tree.data() << "\n";
  for (auto iter = tree.filesBegin(); iter != tree.filesEnd(); ++iter) {
    dumpTree<NodeDataT>(stream, *iter->second, level + 1);
  }
}

}  // namespace usvfs::shared
