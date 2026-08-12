#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <bits/stdc++.h>
using namespace std;

static const char* DB_FILE = "bptree.db";
static const int PAGE_SIZE = 4096;

using pgid_t = uint64_t;
static const pgid_t NIL = 0;

struct NodeHeader {
    uint8_t is_leaf;
    uint8_t pad[3];
    uint32_t num;
    pgid_t parent;
    pgid_t next;
    pgid_t prev;
} __attribute__((packed));

struct LeafRec {
    char key[64];
    int value;
    uint32_t key_len;
    uint32_t deleted;
} __attribute__((packed));

struct InternalRec {
    char key[64];
    int value;
    pgid_t child;
    uint32_t key_len;
} __attribute__((packed));

static const int LEAF_MAX = 50;
static const int INTERNAL_MAX = 50;

string get_key(const LeafRec& r) { return string(r.key, r.key_len); }
string get_key(const InternalRec& r) { return string(r.key, r.key_len); }
void set_key(LeafRec& r, const string& s) {
    r.key_len = min((uint32_t)s.size(), (uint32_t)64);
    memcpy(r.key, s.data(), r.key_len);
}
void set_key(InternalRec& r, const string& s) {
    r.key_len = min((uint32_t)s.size(), (uint32_t)64);
    memcpy(r.key, s.data(), r.key_len);
}

int cmp(const InternalRec& a, const string& key, int value) {
    string ak = get_key(a);
    if (ak != key) return ak < key ? -1 : 1;
    if (a.value == value) return 0;
    return a.value < value ? -1 : 1;
}

class Pager {
    int fd;
    char* base;
    size_t mapped_size;
    size_t file_size;
public:
    Pager() : fd(-1), base(nullptr), mapped_size(0), file_size(0) {}
    ~Pager() { close(); }

    bool open_or_create(const char* path) {
        fd = ::open(path, O_RDWR | O_CREAT, 0666);
        if (fd < 0) return false;
        off_t sz = lseek(fd, 0, SEEK_END);
        if (sz < (off_t)PAGE_SIZE) {
            if (ftruncate(fd, PAGE_SIZE) < 0) { ::close(fd); fd = -1; return false; }
            sz = PAGE_SIZE;
            // init header
            lseek(fd, 0, SEEK_SET);
            char buf[PAGE_SIZE] = {};
            pgid_t* h = (pgid_t*)buf;
            h[0] = 2;
            h[1] = NIL;
            ::write(fd, buf, PAGE_SIZE);
        }
        file_size = sz;
        mapped_size = sz;
        base = (char*)mmap(nullptr, mapped_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (base == MAP_FAILED) { ::close(fd); fd = -1; base = nullptr; return false; }
        return true;
    }

    void ensure_size(size_t needed) {
        if (needed <= mapped_size) return;
        size_t new_size = mapped_size;
        while (new_size < needed) new_size *= 2;
        if (ftruncate(fd, new_size) < 0) return;
        munmap(base, mapped_size);
        base = (char*)mmap(nullptr, new_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        mapped_size = new_size;
        file_size = new_size;
    }

    void close() {
        if (base) { msync(base, mapped_size, MS_SYNC); munmap(base, mapped_size); base = nullptr; }
        if (fd >= 0) { ::close(fd); fd = -1; }
    }

    pgid_t root() {
        pgid_t r; memcpy(&r, base + sizeof(pgid_t), sizeof(pgid_t)); return r;
    }
    void set_root(pgid_t r) {
        memcpy(base + sizeof(pgid_t), &r, sizeof(pgid_t));
    }
    pgid_t next_free() {
        pgid_t r; memcpy(&r, base, sizeof(pgid_t)); return r;
    }
    void set_next_free(pgid_t r) {
        memcpy(base, &r, sizeof(pgid_t));
    }
    pgid_t alloc() {
        pgid_t id = next_free();
        set_next_free(id + 1);
        ensure_size((id + 1) * PAGE_SIZE);
        return id;
    }
    void read(pgid_t id, char* buf) {
        if ((size_t)id * PAGE_SIZE < mapped_size) {
            memcpy(buf, base + (size_t)id * PAGE_SIZE, PAGE_SIZE);
        } else {
            memset(buf, 0, PAGE_SIZE);
        }
    }
    void write(pgid_t id, const char* buf) {
        ensure_size((id + 1) * PAGE_SIZE);
        memcpy(base + (size_t)id * PAGE_SIZE, buf, PAGE_SIZE);
    }
};

class Node {
public:
    char buf[PAGE_SIZE];
    pgid_t pid;
    Pager* pager;
    NodeHeader* hdr() const { return (NodeHeader*)buf; }
    bool leaf() const { return hdr()->is_leaf; }
    void set_leaf(bool v) { hdr()->is_leaf = v ? 1 : 0; }
    uint32_t num() const { return hdr()->num; }
    void set_num(uint32_t n) { hdr()->num = n; }
    pgid_t parent() const { return hdr()->parent; }
    void set_parent(pgid_t p) { hdr()->parent = p; }
    pgid_t next() const { return hdr()->next; }
    void set_next(pgid_t p) { hdr()->next = p; }
    pgid_t prev() const { return hdr()->prev; }
    void set_prev(pgid_t p) { hdr()->prev = p; }

    void init(bool lf, pgid_t id, Pager* p) {
        memset(buf, 0, PAGE_SIZE);
        pid = id; pager = p; set_leaf(lf); set_num(0);
        set_parent(NIL); set_next(NIL); set_prev(NIL);
    }
    void load(pgid_t id, Pager* p) { pid = id; pager = p; pager->read(id, buf); }
    void save() { pager->write(pid, buf); }

    LeafRec* leaf_recs() { return (LeafRec*)(buf + sizeof(NodeHeader)); }
    InternalRec* internal_recs() { return (InternalRec*)(buf + sizeof(NodeHeader)); }

    vector<LeafRec> get_leaf_vec() {
        vector<LeafRec> v;
        LeafRec* p = leaf_recs();
        for (uint32_t i = 0; i < num(); ++i) v.push_back(p[i]);
        return v;
    }
    void set_leaf_vec(const vector<LeafRec>& v) {
        set_num(v.size());
        LeafRec* p = leaf_recs();
        for (size_t i = 0; i < v.size(); ++i) p[i] = v[i];
    }
    vector<InternalRec> get_internal_vec() {
        vector<InternalRec> v;
        InternalRec* p = internal_recs();
        for (uint32_t i = 0; i < num(); ++i) v.push_back(p[i]);
        return v;
    }
    void set_internal_vec(const vector<InternalRec>& v) {
        set_num(v.size());
        InternalRec* p = internal_recs();
        for (size_t i = 0; i < v.size(); ++i) p[i] = v[i];
    }
};

class BPTree {
    Pager pager;
public:
    bool open(const char* path) { return pager.open_or_create(path); }

    void insert(const string& key, int value) {
        pgid_t root = pager.root();
        if (root == NIL) {
            Node n; n.init(true, pager.alloc(), &pager);
            LeafRec r; set_key(r, key); r.value = value; r.deleted = 0;
            n.set_leaf_vec({r});
            n.save();
            pager.set_root(n.pid);
            return;
        }
        vector<pgid_t> path;
        pgid_t leaf_pid = find_leaf(root, key, value, path);
        Node leaf = load_node(leaf_pid);
        auto v = leaf.get_leaf_vec();
        LeafRec nr; set_key(nr, key); nr.value = value; nr.deleted = 0;
        auto it = lower_bound(v.begin(), v.end(), nr,
            [](const LeafRec& a, const LeafRec& b) {
                string ak = get_key(a), bk = get_key(b);
                if (ak != bk) return ak < bk;
                return a.value < b.value;
            });
        if (it != v.end() && get_key(*it) == key && it->value == value) {
            if (it->deleted) {
                it->deleted = 0;
                leaf.set_leaf_vec(v);
                leaf.save();
            }
            return;
        }
        v.insert(it, nr);
        if ((int)v.size() <= LEAF_MAX) {
            leaf.set_leaf_vec(v);
            leaf.save();
        } else {
            split_leaf(leaf, v, path);
        }
    }

    void remove(const string& key, int value) {
        pgid_t root = pager.root();
        if (root == NIL) return;
        vector<pgid_t> path;
        pgid_t leaf_pid = find_leaf(root, key, value, path);
        Node leaf = load_node(leaf_pid);
        auto v = leaf.get_leaf_vec();
        LeafRec target; set_key(target, key); target.value = value; target.deleted = 0;
        auto it = lower_bound(v.begin(), v.end(), target,
            [](const LeafRec& a, const LeafRec& b) {
                string ak = get_key(a), bk = get_key(b);
                if (ak != bk) return ak < bk;
                return a.value < b.value;
            });
        if (it != v.end() && get_key(*it) == key && it->value == value && !it->deleted) {
            it->deleted = 1;
            leaf.set_leaf_vec(v);
            leaf.save();
        }
    }

    vector<int> find(const string& key) {
        vector<int> res;
        pgid_t root = pager.root();
        if (root == NIL) return res;
        vector<pgid_t> path;
        pgid_t leaf_pid = find_leaf(root, key, INT_MIN, path);
        Node leaf = load_node(leaf_pid);
        pgid_t cur = leaf_pid;
        while (cur != NIL) {
            Node n = load_node(cur);
            auto v = n.get_leaf_vec();
            bool has_larger = false;
            for (auto& r : v) {
                string k = get_key(r);
                if (k == key && !r.deleted) res.push_back(r.value);
                if (k > key) { has_larger = true; break; }
            }
            if (has_larger) break;
            cur = n.next();
        }
        sort(res.begin(), res.end());
        return res;
    }

private:
    Node load_node(pgid_t id) { Node n; n.load(id, &pager); return n; }

    pgid_t find_leaf(pgid_t root, const string& key, int value, vector<pgid_t>& path) {
        pgid_t cur = root;
        while (true) {
            Node node = load_node(cur);
            if (node.leaf()) return cur;
            path.push_back(cur);
            auto v = node.get_internal_vec();
            int idx = 0;
            for (int i = 0; i < (int)v.size(); ++i) {
                if (cmp(v[i], key, value) > 0) break;
                idx = i;
            }
            cur = v[idx].child;
        }
    }

    void split_leaf(Node& leaf, const vector<LeafRec>& v, const vector<pgid_t>& path) {
        size_t mid = v.size() / 2;
        vector<LeafRec> left(v.begin(), v.begin() + mid);
        vector<LeafRec> right(v.begin() + mid, v.end());
        Node sibling; sibling.init(true, pager.alloc(), &pager);
        leaf.set_leaf_vec(left);
        sibling.set_leaf_vec(right);
        sibling.set_next(leaf.next());
        sibling.set_prev(leaf.pid);
        leaf.set_next(sibling.pid);
        if (sibling.next() != NIL) {
            Node old = load_node(sibling.next());
            old.set_prev(sibling.pid);
            old.save();
        }
        leaf.save();
        sibling.save();
        insert_internal(path, leaf.pid, get_key(right[0]), right[0].value, sibling.pid);
    }

    void insert_internal(const vector<pgid_t>& path, pgid_t left_pid, const string& key, int value, pgid_t right_pid) {
        if (path.empty()) {
            Node root; root.init(false, pager.alloc(), &pager);
            InternalRec r1, r2;
            set_key(r1, ""); r1.value = INT_MIN; r1.child = left_pid;
            set_key(r2, key); r2.value = value; r2.child = right_pid;
            root.set_internal_vec({r1, r2});
            set_child_parent(left_pid, root.pid);
            set_child_parent(right_pid, root.pid);
            root.save();
            pager.set_root(root.pid);
            return;
        }
        pgid_t parent_pid = path.back();
        Node parent = load_node(parent_pid);
        auto v = parent.get_internal_vec();
        size_t idx = 0;
        for (; idx < v.size(); ++idx) if (v[idx].child == left_pid) break;
        InternalRec nr; set_key(nr, key); nr.value = value; nr.child = right_pid;
        v.insert(v.begin() + idx + 1, nr);
        if ((int)v.size() <= INTERNAL_MAX) {
            parent.set_internal_vec(v);
            set_child_parent(right_pid, parent_pid);
            parent.save();
        } else {
            split_internal(parent, v, vector<pgid_t>(path.begin(), path.end() - 1));
        }
    }

    void split_internal(Node& node, const vector<InternalRec>& v, const vector<pgid_t>& path) {
        size_t mid = v.size() / 2;
        vector<InternalRec> left(v.begin(), v.begin() + mid);
        vector<InternalRec> right(v.begin() + mid, v.end());
        string sep_key = get_key(right[0]);
        int sep_value = right[0].value;
        Node sibling; sibling.init(false, pager.alloc(), &pager);
        node.set_internal_vec(left);
        sibling.set_internal_vec(right);
        set_children_parent(node);
        set_children_parent(sibling);
        node.save();
        sibling.save();
        insert_internal(path, node.pid, sep_key, sep_value, sibling.pid);
    }

    void set_child_parent(pgid_t child, pgid_t parent) {
        Node n = load_node(child);
        n.set_parent(parent);
        n.save();
    }
    void set_children_parent(Node& node) {
        auto v = node.get_internal_vec();
        for (auto& r : v) set_child_parent(r.child, node.pid);
    }
};

int main() {
    ios::sync_with_stdio(false);
    cin.tie(nullptr);
    BPTree tree;
    tree.open(DB_FILE);
    int n;
    if (!(cin >> n)) return 0;
    string cmd;
    for (int i = 0; i < n; ++i) {
        cin >> cmd;
        if (cmd == "insert") {
            string idx; int val;
            cin >> idx >> val;
            tree.insert(idx, val);
        } else if (cmd == "delete") {
            string idx; int val;
            cin >> idx >> val;
            tree.remove(idx, val);
        } else if (cmd == "find") {
            string idx;
            cin >> idx;
            vector<int> vals = tree.find(idx);
            if (vals.empty()) {
                cout << "null\n";
            } else {
                for (size_t j = 0; j < vals.size(); ++j) {
                    if (j) cout << ' ';
                    cout << vals[j];
                }
                cout << '\n';
            }
        }
    }
    return 0;
}
