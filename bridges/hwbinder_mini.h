#pragma once

// Minimal, self-contained Linux /dev/hwbinder wire codec + transport helper for
// standalone Android 64-bit bridge daemons. Zero dependency on libhidlbase.so
// or libc++.so, enabling clean compilation against standard NDK r27c (API 35)
// while communicating bit-identically with VNDK 31 vendor HIDL services.

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#ifdef __ANDROID__
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <android/log.h>
#endif

namespace rosemary_hw {

// Ensure host-side unit tests share exact 64-bit Linux binder ABI types.
#ifndef __ANDROID__
#ifndef BINDER_TYPE_BINDER
#define BINDER_TYPE_BINDER 0x73622a85u
#endif
#ifndef BINDER_TYPE_HANDLE
#define BINDER_TYPE_HANDLE 0x73682a85u
#endif
#ifndef BINDER_TYPE_PTR
#define BINDER_TYPE_PTR 0x70742a85u
#endif
#ifndef FLAT_BINDER_FLAG_ACCEPTS_FDS
#define FLAT_BINDER_FLAG_ACCEPTS_FDS 0x100u
#endif
#ifndef TF_ONE_WAY
#define TF_ONE_WAY 0x01u
#endif
#ifndef BINDER_BUFFER_FLAG_HAS_PARENT
#define BINDER_BUFFER_FLAG_HAS_PARENT 0x01u
#endif
typedef uint64_t binder_size_t;
typedef uint64_t binder_uintptr_t;
struct binder_object_header {
    uint32_t type;
};
struct flat_binder_object {
    struct binder_object_header hdr;
    uint32_t flags;
    union {
        binder_uintptr_t binder;
        uint32_t handle;
    };
    binder_uintptr_t cookie;
};
struct binder_buffer_object {
    struct binder_object_header hdr;
    uint32_t flags;
    binder_uintptr_t buffer;
    binder_size_t length;
    binder_size_t parent;
    binder_size_t parent_offset;
};
#endif

// Standard HIDL IBase@1.0 reserved transaction codes
enum : uint32_t {
    HIDL_PING_TRANSACTION = 256921159u,
    HIDL_INTERFACE_CHAIN_TRANSACTION = 256067662u,
    HIDL_DEBUG_TRANSACTION = 256131655u,
    HIDL_INTERFACE_DESCRIPTOR_TRANSACTION = 256136003u,
    HIDL_GET_HASH_CHAIN_TRANSACTION = 256398152u,
    HIDL_SET_HAL_INSTRUMENTATION_TRANSACTION = 256462420u,
    HIDL_LINK_TO_DEATH_TRANSACTION = 256660548u,
    HIDL_GET_SYSPROPS_CHANGED_TRANSACTION = 257120595u,
    HIDL_GET_DEBUG_INFO_TRANSACTION = 257049926u,
    HIDL_UNLINK_TO_DEATH_TRANSACTION = 257250372u,
};

// IServiceManager@1.0 transaction codes (verified from HOS1 libhidlbase.so)
enum : uint32_t {
    HWSM_GET_TRANSACTION = 1u,
    HWSM_ADD_TRANSACTION = 2u,
    HWSM_GET_TRANSPORT_TRANSACTION = 3u,
    HWSM_ADD_WITH_CHAIN_TRANSACTION = 12u,
};

inline constexpr const char* kHwServiceManagerDescriptor = "android.hidl.manager@1.0::IServiceManager";
inline constexpr const char* kHwServiceManager12Descriptor = "android.hidl.manager@1.2::IServiceManager";
inline constexpr const char* kIBaseDescriptor = "android.hidl.base@1.0::IBase";

// Verified SHA-256 of android.hidl.base@1.0::IBase from libhidlbase.so
inline constexpr uint8_t kIBaseHash[32] = {
    0xec, 0x7f, 0xd7, 0x9e, 0xd0, 0x2d, 0xfa, 0x85,
    0xbc, 0x49, 0x94, 0x26, 0xad, 0xae, 0x3e, 0xbe,
    0x23, 0xef, 0x05, 0x24, 0xf3, 0xcd, 0x69, 0x57,
    0x13, 0x93, 0x24, 0xb8, 0x3b, 0x18, 0xca, 0x4c,
};

struct WireHidlString {
    uint64_t buffer_ptr;
    uint32_t size;
    uint8_t owns_buffer;
    uint8_t pad[3];
};
static_assert(sizeof(WireHidlString) == 16, "WireHidlString must be 16 bytes");

struct WireHidlVec {
    uint64_t buffer_ptr;
    uint32_t size;
    uint8_t owns_buffer;
    uint8_t pad[3];
};
static_assert(sizeof(WireHidlVec) == 16, "WireHidlVec must be 16 bytes");

struct WireDebugInfo {
    int32_t pid;
    uint32_t pad0;
    uint64_t ptr;
    int32_t arch; // 2 == IS_64BIT
    uint32_t pad1;
};
static_assert(sizeof(WireDebugInfo) == 24, "WireDebugInfo must be 24 bytes");

inline constexpr size_t align4(size_t v) { return (v + 3u) & ~size_t(3u); }
inline constexpr size_t align8(size_t v) { return (v + 7u) & ~size_t(7u); }

// Fixed-capacity backing storage for scatter-gather payload allocations whose
// addresses remain stable while building a single transaction/reply.
class HidlWriter {
public:
    static constexpr size_t kMaxDataBytes = 4096;
    static constexpr size_t kMaxOffsets = 64;
    static constexpr size_t kMaxArenaBytes = 8192;

    HidlWriter() : data_len_(0), offset_count_(0), arena_len_(0), buffers_size_(0) {
        memset(data_, 0, sizeof(data_));
        memset(offsets_, 0, sizeof(offsets_));
        memset(arena_, 0, sizeof(arena_));
    }

    const uint8_t* data() const { return data_; }
    size_t data_size() const { return data_len_; }
    const binder_size_t* offsets() const { return offsets_; }
    size_t offsets_size() const { return offset_count_ * sizeof(binder_size_t); }
    size_t offset_count() const { return offset_count_; }
    size_t buffers_size() const { return buffers_size_; }

    bool ok() const { return !overflow_; }

    bool writeRaw(const void* src, size_t len) {
        size_t padded = align4(len);
        if (overflow_ || data_len_ + padded > kMaxDataBytes) {
            overflow_ = true;
            return false;
        }
        memcpy(data_ + data_len_, src, len);
        if (padded > len) {
            memset(data_ + data_len_ + len, 0, padded - len);
        }
        data_len_ += padded;
        return true;
    }

    bool writeInt32(int32_t v) { return writeRaw(&v, sizeof(v)); }
    bool writeUint32(uint32_t v) { return writeRaw(&v, sizeof(v)); }
    bool writeInt64(int64_t v) { return writeRaw(&v, sizeof(v)); }
    bool writeBool(bool v) {
        uint32_t padded = v ? 1u : 0u;
        return writeUint32(padded);
    }

    bool writeInterfaceToken(const char* iface) {
        size_t len = strlen(iface);
        return writeRaw(iface, len + 1);
    }

    bool writeStatusOk() { return writeInt32(0); }

    bool writeStrongBinderLocal(uintptr_t ptr, uintptr_t cookie) {
        struct flat_binder_object obj;
        memset(&obj, 0, sizeof(obj));
        obj.hdr.type = BINDER_TYPE_BINDER;
        obj.flags = 0x7fu | FLAT_BINDER_FLAG_ACCEPTS_FDS;
        obj.binder = static_cast<binder_uintptr_t>(ptr);
        obj.cookie = static_cast<binder_uintptr_t>(cookie);
        size_t obj_idx = 0;
        return writeBinderObject(&obj, sizeof(obj), &obj_idx);
    }

    bool writeNullBinder() {
        struct flat_binder_object obj;
        memset(&obj, 0, sizeof(obj));
        obj.hdr.type = BINDER_TYPE_BINDER;
        obj.flags = 0x7fu;
        return writeRaw(&obj, sizeof(obj));
    }

    bool writeHidlString(const char* s, size_t len) {
        WireHidlString* hs = reinterpret_cast<WireHidlString*>(allocArena(sizeof(WireHidlString)));
        char* cbuf = reinterpret_cast<char*>(allocArena(len + 1));
        if (!hs || !cbuf) return false;
        memcpy(cbuf, s, len);
        cbuf[len] = '\0';
        hs->buffer_ptr = reinterpret_cast<uintptr_t>(cbuf);
        hs->size = static_cast<uint32_t>(len);
        hs->owns_buffer = 0;
        size_t str_obj_idx = 0;
        if (!writeBufferObj(hs, sizeof(WireHidlString), 0, 0, 0, &str_obj_idx)) return false;
        size_t chr_obj_idx = 0;
        return writeBufferObj(cbuf, len + 1, BINDER_BUFFER_FLAG_HAS_PARENT, str_obj_idx, 0, &chr_obj_idx);
    }

    bool writeHidlString(const char* s) { return writeHidlString(s, s ? strlen(s) : 0); }

    // Write a standalone fixed/element vector hidl_vec<T> where each element has stride `elem_size`.
    bool writeHidlVec(const void* elems, size_t count, size_t elem_size) {
        WireHidlVec* hv = reinterpret_cast<WireHidlVec*>(allocArena(sizeof(WireHidlVec)));
        if (!hv) return false;
        void* payload = nullptr;
        size_t payload_bytes = count * elem_size;
        if (payload_bytes > 0) {
            payload = allocArena(payload_bytes);
            if (!payload) return false;
            memcpy(payload, elems, payload_bytes);
        }
        hv->buffer_ptr = reinterpret_cast<uintptr_t>(payload);
        hv->size = static_cast<uint32_t>(count);
        hv->owns_buffer = 0;
        size_t vec_obj_idx = 0;
        if (!writeBufferObj(hv, sizeof(WireHidlVec), 0, 0, 0, &vec_obj_idx)) return false;
        if (payload_bytes > 0) {
            size_t child_idx = 0;
            if (!writeBufferObj(payload, payload_bytes, BINDER_BUFFER_FLAG_HAS_PARENT, vec_obj_idx, 0, &child_idx)) {
                return false;
            }
        }
        return true;
    }

    // Write hidl_vec<hidl_string> (used for IBase::interfaceChain).
    bool writeHidlStringVec(const char* const* strings, size_t count) {
        WireHidlVec* hv = reinterpret_cast<WireHidlVec*>(allocArena(sizeof(WireHidlVec)));
        if (!hv) return false;
        WireHidlString* arr = nullptr;
        if (count > 0) {
            arr = reinterpret_cast<WireHidlString*>(allocArena(count * sizeof(WireHidlString)));
            if (!arr) return false;
        }
        hv->buffer_ptr = reinterpret_cast<uintptr_t>(arr);
        hv->size = static_cast<uint32_t>(count);
        hv->owns_buffer = 0;

        size_t vec_obj_idx = 0;
        if (!writeBufferObj(hv, sizeof(WireHidlVec), 0, 0, 0, &vec_obj_idx)) return false;
        if (count == 0) return true;

        char* cbufs[16];
        size_t clens[16];
        if (count > 16) {
            overflow_ = true;
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            size_t slen = strlen(strings[i]);
            clens[i] = slen;
            cbufs[i] = reinterpret_cast<char*>(allocArena(slen + 1));
            if (!cbufs[i]) return false;
            memcpy(cbufs[i], strings[i], slen + 1);
            arr[i].buffer_ptr = reinterpret_cast<uintptr_t>(cbufs[i]);
            arr[i].size = static_cast<uint32_t>(slen);
            arr[i].owns_buffer = 0;
            memset(arr[i].pad, 0, sizeof(arr[i].pad));
        }

        size_t arr_obj_idx = 0;
        if (!writeBufferObj(arr, count * sizeof(WireHidlString), BINDER_BUFFER_FLAG_HAS_PARENT, vec_obj_idx, 0, &arr_obj_idx)) {
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            size_t ch_idx = 0;
            if (!writeBufferObj(cbufs[i], clens[i] + 1, BINDER_BUFFER_FLAG_HAS_PARENT, arr_obj_idx, i * sizeof(WireHidlString), &ch_idx)) {
                return false;
            }
        }
        return true;
    }

    // Write WireDebugInfo directly as a binder_buffer_object (matches HIDL struct serialization).
    bool writeDebugInfo(int32_t pid, uint64_t ptr_val, int32_t arch) {
        WireDebugInfo* dbg = reinterpret_cast<WireDebugInfo*>(allocArena(sizeof(WireDebugInfo)));
        if (!dbg) return false;
        dbg->pid = pid;
        dbg->ptr = ptr_val;
        dbg->arch = arch;
        size_t idx = 0;
        return writeBufferObj(dbg, sizeof(WireDebugInfo), 0, 0, 0, &idx);
    }

private:
    bool writeBinderObject(const void* obj, size_t len, size_t* out_offset_idx) {
        if (overflow_ || offset_count_ >= kMaxOffsets || data_len_ + len > kMaxDataBytes) {
            overflow_ = true;
            return false;
        }
        offsets_[offset_count_] = data_len_;
        *out_offset_idx = offset_count_;
        offset_count_++;
        memcpy(data_ + data_len_, obj, len);
        data_len_ += len;
        return true;
    }

    bool writeBufferObj(const void* buf, size_t len, uint32_t flags, size_t parent_idx, size_t parent_off, size_t* out_idx) {
        struct binder_buffer_object bbo;
        memset(&bbo, 0, sizeof(bbo));
        bbo.hdr.type = BINDER_TYPE_PTR;
        bbo.flags = flags;
        bbo.buffer = reinterpret_cast<binder_uintptr_t>(buf);
        bbo.length = len;
        bbo.parent = parent_idx;
        bbo.parent_offset = parent_off;
        if (!writeBinderObject(&bbo, sizeof(bbo), out_idx)) return false;
        buffers_size_ += align8(len);
        return true;
    }

    void* allocArena(size_t bytes) {
        size_t aligned = align8(bytes ? bytes : 1);
        if (overflow_ || arena_len_ + aligned > kMaxArenaBytes) {
            overflow_ = true;
            return nullptr;
        }
        void* p = arena_ + arena_len_;
        memset(p, 0, aligned);
        arena_len_ += aligned;
        return p;
    }

    uint8_t data_[kMaxDataBytes];
    binder_size_t offsets_[kMaxOffsets];
    uint8_t arena_[kMaxArenaBytes];
    size_t data_len_;
    size_t offset_count_;
    size_t arena_len_;
    size_t buffers_size_;
    bool overflow_ = false;
};

class HidlReader {
public:
    HidlReader(const void* data, size_t size, const void* offsets = nullptr, size_t offsets_size = 0)
        : data_(static_cast<const uint8_t*>(data)),
          size_(size),
          offsets_(static_cast<const binder_size_t*>(offsets)),
          offset_count_(offsets_size / sizeof(binder_size_t)),
          pos_(0) {}

    size_t pos() const { return pos_; }
    size_t remaining() const { return pos_ <= size_ ? size_ - pos_ : 0; }

    bool readBytes(void* dst, size_t len) {
        size_t padded = align4(len);
        if (pos_ + padded > size_) return false;
        memcpy(dst, data_ + pos_, len);
        pos_ += padded;
        return true;
    }

    bool readInt32(int32_t* out) { return readBytes(out, sizeof(*out)); }
    bool readUint32(uint32_t* out) { return readBytes(out, sizeof(*out)); }
    bool readBool(bool* out) {
        uint32_t v = 0;
        if (!readUint32(&v)) return false;
        *out = (v != 0);
        return true;
    }

    bool enforceInterface(const char* expected) {
        if (pos_ >= size_) return false;
        const char* base = reinterpret_cast<const char*>(data_ + pos_);
        size_t max_len = size_ - pos_;
        const void* nul = memchr(base, '\0', max_len);
        if (!nul) return false;
        size_t slen = static_cast<const char*>(nul) - base;
        if (strcmp(base, expected) != 0) return false;
        size_t adv = align4(slen + 1);
        if (pos_ + adv > size_) return false;
        pos_ += adv;
        return true;
    }

    bool readBinderHandle(uint32_t* out_handle, bool* out_is_handle) {
        if (pos_ + sizeof(struct flat_binder_object) > size_) return false;
        struct flat_binder_object obj;
        memcpy(&obj, data_ + pos_, sizeof(obj));
        pos_ += sizeof(obj);
        if (obj.hdr.type == BINDER_TYPE_HANDLE) {
            *out_is_handle = true;
            *out_handle = obj.handle;
            return true;
        }
        *out_is_handle = false;
        *out_handle = 0;
        return obj.binder == 0 && obj.hdr.type == BINDER_TYPE_BINDER;
    }

    bool readBufferPtr(const void** out_ptr, size_t* out_len) {
        if (pos_ + sizeof(struct binder_buffer_object) > size_) return false;
        struct binder_buffer_object bbo;
        memcpy(&bbo, data_ + pos_, sizeof(bbo));
        pos_ += sizeof(bbo);
        if (bbo.hdr.type != BINDER_TYPE_PTR) return false;
        *out_ptr = reinterpret_cast<const void*>(static_cast<uintptr_t>(bbo.buffer));
        *out_len = static_cast<size_t>(bbo.length);
        return true;
    }

    bool readHidlString(const char** out_str, uint32_t* out_len) {
        const void* bptr = nullptr;
        size_t blen = 0;
        if (!readBufferPtr(&bptr, &blen) || !bptr || blen < sizeof(WireHidlString)) return false;
        WireHidlString hs;
        memcpy(&hs, bptr, sizeof(hs));
        if (hs.size > 0) {
            const void* cptr = nullptr;
            size_t clen = 0;
            if (!readBufferPtr(&cptr, &clen) || !cptr || clen < hs.size + 1) return false;
            *out_str = static_cast<const char*>(cptr);
            *out_len = hs.size;
        } else {
            // Skip child buffer if sent for empty string (buffer len == 1 for '\0')
            if (pos_ + sizeof(struct binder_buffer_object) <= size_) {
                struct binder_buffer_object next_bbo;
                memcpy(&next_bbo, data_ + pos_, sizeof(next_bbo));
                if (next_bbo.hdr.type == BINDER_TYPE_PTR && (next_bbo.flags & BINDER_BUFFER_FLAG_HAS_PARENT)) {
                    pos_ += sizeof(next_bbo);
                }
            }
            *out_str = "";
            *out_len = 0;
        }
        return true;
    }

    template <typename T>
    bool readHidlVec(const T** out_elems, uint32_t* out_count) {
        const void* bptr = nullptr;
        size_t blen = 0;
        if (!readBufferPtr(&bptr, &blen) || !bptr || blen < sizeof(WireHidlVec)) return false;
        WireHidlVec hv;
        memcpy(&hv, bptr, sizeof(hv));
        if (hv.size == 0) {
            *out_elems = nullptr;
            *out_count = 0;
            return true;
        }
        const void* eptr = nullptr;
        size_t elen = 0;
        if (!readBufferPtr(&eptr, &elen) || !eptr) return false;
        if (elen < static_cast<size_t>(hv.size) * sizeof(T)) return false;
        *out_elems = static_cast<const T*>(eptr);
        *out_count = hv.size;
        return true;
    }

    size_t offsetCount() const { return offset_count_; }
    const binder_size_t* offsets() const { return offsets_; }

private:
    const uint8_t* data_;
    size_t size_;
    const binder_size_t* offsets_;
    size_t offset_count_;
    size_t pos_;
};

#ifdef __ANDROID__
class HwBinderTransport {
public:
    using TxnHandler = void (*)(void* ctx,
                                const struct binder_transaction_data* tr,
                                HidlReader* reader,
                                HidlWriter* reply,
                                bool* out_send_reply);
    using RefDropHandler = void (*)(void* ctx, uintptr_t binder_ptr, uintptr_t cookie);

    HwBinderTransport() = default;
    ~HwBinderTransport() { close(); }

    HwBinderTransport(const HwBinderTransport&) = delete;
    HwBinderTransport& operator=(const HwBinderTransport&) = delete;

    bool open(size_t max_threads = 2) {
        pthread_mutex_lock(&mu_);
        if (fd_ >= 0) {
            pthread_mutex_unlock(&mu_);
            return true;
        }
        int fd = ::open("/dev/hwbinder", O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            pthread_mutex_unlock(&mu_);
            return false;
        }
        void* mapped = ::mmap(nullptr, kMapSize, PROT_READ, MAP_PRIVATE, fd, 0);
        if (mapped == MAP_FAILED) {
            ::close(fd);
            pthread_mutex_unlock(&mu_);
            return false;
        }
        uint32_t max_th = static_cast<uint32_t>(max_threads);
        ::ioctl(fd, BINDER_SET_MAX_THREADS, &max_th);
        fd_ = fd;
        mapped_ = mapped;
        max_threads_ = max_threads;
        pthread_mutex_unlock(&mu_);
        return true;
    }

    void close() {
        pthread_mutex_lock(&mu_);
        if (mapped_ && mapped_ != MAP_FAILED) {
            ::munmap(mapped_, kMapSize);
            mapped_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        pthread_mutex_unlock(&mu_);
    }

    void incRefs(uint32_t handle) { sendHandleCmd(BC_INCREFS, handle); sendHandleCmd(BC_ACQUIRE, handle); }
    void decRefs(uint32_t handle) { sendHandleCmd(BC_RELEASE, handle); sendHandleCmd(BC_DECREFS, handle); }

    // Synchronous call from a non-looper client thread (drains BR_NOOP/INCREFS/REPLY cleanly).
    bool transactSync(uint32_t handle,
                      uint32_t code,
                      const HidlWriter& req,
                      bool oneway,
                      void* reply_ctx,
                      void (*on_reply)(void* ctx, const uint8_t* data, size_t size, const binder_size_t* offs, size_t offs_sz),
                      bool* out_dead = nullptr) {
        if (out_dead) *out_dead = false;
        if (!req.ok() || fd_ < 0) return false;

        pthread_mutex_lock(&client_mu_);
        struct {
            uint32_t cmd;
            struct binder_transaction_data_sg tr_sg;
        } __attribute__((packed)) writebuf;
        memset(&writebuf, 0, sizeof(writebuf));
        writebuf.cmd = BC_TRANSACTION_SG;
        writebuf.tr_sg.transaction_data.target.handle = handle;
        writebuf.tr_sg.transaction_data.code = code;
        writebuf.tr_sg.transaction_data.flags = oneway ? TF_ONE_WAY : 0u;
        writebuf.tr_sg.transaction_data.data_size = req.data_size();
        writebuf.tr_sg.transaction_data.offsets_size = req.offsets_size();
        writebuf.tr_sg.transaction_data.data.ptr.buffer = reinterpret_cast<binder_uintptr_t>(req.data());
        writebuf.tr_sg.transaction_data.data.ptr.offsets = reinterpret_cast<binder_uintptr_t>(req.offsets());
        writebuf.tr_sg.buffers_size = req.buffers_size();

        uint8_t readbuf[512];
        struct binder_write_read bwr;
        memset(&bwr, 0, sizeof(bwr));
        bwr.write_buffer = reinterpret_cast<binder_uintptr_t>(&writebuf);
        bwr.write_size = sizeof(writebuf);
        bwr.read_buffer = reinterpret_cast<binder_uintptr_t>(readbuf);
        bwr.read_size = sizeof(readbuf);

        bool got_terminal = false;
        bool ok = false;
        while (!got_terminal) {
            if (::ioctl(fd_, BINDER_WRITE_READ, &bwr) < 0) {
                if (errno == EINTR) continue;
#ifdef __ANDROID__
                __android_log_print(ANDROID_LOG_WARN, "rosemary_hwbinder",
                                    "transactSync(handle=%u, code=%u) ioctl err=%d (%s)",
                                    handle, code, errno, strerror(errno));
#endif
                break;
            }
            size_t off = 0;
            while (off + sizeof(uint32_t) <= bwr.read_consumed) {
                uint32_t cmd;
                memcpy(&cmd, readbuf + off, sizeof(cmd));
                off += sizeof(cmd);
                switch (cmd) {
                    case BR_NOOP:
                    case BR_TRANSACTION_COMPLETE:
                        if (oneway && cmd == BR_TRANSACTION_COMPLETE) {
                            ok = true;
                            got_terminal = true;
                        }
                        break;
                    case BR_DEAD_REPLY:
                    case BR_FAILED_REPLY:
#ifdef __ANDROID__
                        __android_log_print(ANDROID_LOG_WARN, "rosemary_hwbinder",
                                            "transactSync(handle=%u, code=%u) %s",
                                            handle, code,
                                            cmd == BR_DEAD_REPLY ? "BR_DEAD_REPLY" : "BR_FAILED_REPLY");
#endif
                        if (out_dead && cmd == BR_DEAD_REPLY) *out_dead = true;
                        got_terminal = true;
                        ok = false;
                        break;
                    case BR_REPLY: {
                        struct binder_transaction_data tr;
                        if (off + sizeof(tr) > bwr.read_consumed) { got_terminal = true; break; }
                        memcpy(&tr, readbuf + off, sizeof(tr));
                        off += sizeof(tr);
                        if (on_reply) {
                            on_reply(reply_ctx,
                                     reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(tr.data.ptr.buffer)),
                                     static_cast<size_t>(tr.data_size),
                                     reinterpret_cast<const binder_size_t*>(static_cast<uintptr_t>(tr.data.ptr.offsets)),
                                     static_cast<size_t>(tr.offsets_size));
                        }
                        freeBuffer(tr.data.ptr.buffer);
                        ok = true;
                        got_terminal = true;
                        break;
                    }
                    case BR_INCREFS:
                    case BR_ACQUIRE:
                    case BR_RELEASE:
                    case BR_DECREFS:
                        off += sizeof(struct binder_ptr_cookie);
                        break;
                    case BR_ERROR:
                        off += sizeof(int32_t);
                        break;
                    default:
                        break;
                }
            }
            bwr.write_size = 0;
            bwr.write_consumed = 0;
            bwr.read_consumed = 0;
        }
        pthread_mutex_unlock(&client_mu_);
        return ok;
    }

    // Lookup a HIDL service via hwservicemanager (handle 0, get(fqName, instance)).
    bool getServiceHandle(const char* fqName, const char* instance, uint32_t* out_handle) {
        HidlWriter req;
        req.writeInterfaceToken(kHwServiceManagerDescriptor);
        req.writeHidlString(fqName);
        req.writeHidlString(instance);
        struct GetCtx {
            HwBinderTransport* self = nullptr;
            bool found = false;
            uint32_t handle = 0;
        } ctx{this, false, 0};
        auto cb = [](void* p, const uint8_t* data, size_t sz, const binder_size_t* offs, size_t off_sz) {
            auto* c = static_cast<GetCtx*>(p);
            HidlReader rd(data, sz, offs, off_sz);
            int32_t status = -1;
            bool is_handle = false;
            uint32_t h = 0;
            if (rd.readInt32(&status) && status == 0 && rd.readBinderHandle(&h, &is_handle) && is_handle) {
                // Must acquire handle refs BEFORE transactSync() issues BC_FREE_BUFFER;
                // otherwise kernel binder_transaction_buffer_release() drops the handle immediately.
                c->self->incRefs(h);
                c->found = true;
                c->handle = h;
            }
        };
        if (!transactSync(0, HWSM_GET_TRANSACTION, req, false, &ctx, cb) || !ctx.found) {
            return false;
        }
        *out_handle = ctx.handle;
        return true;
    }

    // Register a local HIDL binder object with hwservicemanager using 1.2 addWithChain
    // (or 1.0 add fallback). Run a looper thread concurrently so hwservicemanager callbacks succeed.
    bool addServiceWithChain(const char* name,
                             uintptr_t binder_ptr,
                             uintptr_t cookie,
                             const char* const* chain,
                             size_t chain_len) {
        HidlWriter req;
        req.writeInterfaceToken(kHwServiceManager12Descriptor);
        req.writeHidlString(name);
        req.writeStrongBinderLocal(binder_ptr, cookie);
        req.writeHidlStringVec(chain, chain_len);
        struct AddCtx {
            int32_t status = -1;
            bool ret = false;
        } ctx;
        auto cb = [](void* p, const uint8_t* data, size_t sz, const binder_size_t* offs, size_t off_sz) {
            auto* c = static_cast<AddCtx*>(p);
            HidlReader rd(data, sz, offs, off_sz);
            if (rd.readInt32(&c->status) && c->status == 0) {
                rd.readBool(&c->ret);
            }
        };
        if (transactSync(0, HWSM_ADD_WITH_CHAIN_TRANSACTION, req, false, &ctx, cb) && ctx.status == 0 && ctx.ret) {
            return true;
        }
        return addService(name, binder_ptr, cookie);
    }

    bool addService(const char* name, uintptr_t binder_ptr, uintptr_t cookie) {
        HidlWriter req;
        req.writeInterfaceToken(kHwServiceManagerDescriptor);
        req.writeHidlString(name);
        req.writeStrongBinderLocal(binder_ptr, cookie);
        struct AddCtx {
            bool ok = false;
        } ctx;
        auto cb = [](void* p, const uint8_t* data, size_t sz, const binder_size_t* offs, size_t off_sz) {
            auto* c = static_cast<AddCtx*>(p);
            HidlReader rd(data, sz, offs, off_sz);
            int32_t status = -1;
            bool ret = false;
            if (rd.readInt32(&status) && status == 0 && rd.readBool(&ret)) {
                c->ok = ret;
            }
        };
        return transactSync(0, HWSM_ADD_TRANSACTION, req, false, &ctx, cb) && ctx.ok;
    }

    // Run blocking server looper thread; spawns up to `max_threads_` workers on BR_SPAWN_LOOPER.
    void runLooper(void* ctx, TxnHandler on_txn, RefDropHandler on_drop, bool is_main) {
        uint32_t enter_cmd = is_main ? BC_ENTER_LOOPER : BC_REGISTER_LOOPER;
        sendUint32Cmd(enter_cmd);

        uint8_t readbuf[4096];
        while (fd_ >= 0) {
            struct binder_write_read bwr;
            memset(&bwr, 0, sizeof(bwr));
            bwr.read_buffer = reinterpret_cast<binder_uintptr_t>(readbuf);
            bwr.read_size = sizeof(readbuf);
            if (::ioctl(fd_, BINDER_WRITE_READ, &bwr) < 0) {
                if (errno == EINTR) continue;
                break;
            }
            size_t off = 0;
            while (off + sizeof(uint32_t) <= bwr.read_consumed) {
                uint32_t cmd;
                memcpy(&cmd, readbuf + off, sizeof(cmd));
                off += sizeof(cmd);
                switch (cmd) {
                    case BR_NOOP:
                    case BR_TRANSACTION_COMPLETE:
                        break;
                    case BR_SPAWN_LOOPER: {
                        pthread_mutex_lock(&mu_);
                        bool spawn = spawned_threads_ < max_threads_;
                        if (spawn) spawned_threads_++;
                        pthread_mutex_unlock(&mu_);
                        if (spawn) {
                            auto* args = static_cast<WorkerArgs*>(calloc(1, sizeof(WorkerArgs)));
                            if (args) {
                                *args = WorkerArgs{this, ctx, on_txn, on_drop};
                                pthread_t tid;
                                if (pthread_create(&tid, nullptr, workerEntry, args) == 0) {
                                    pthread_detach(tid);
                                } else {
                                    free(args);
                                }
                            }
                        }
                        break;
                    }
                    case BR_INCREFS:
                    case BR_ACQUIRE: {
                        if (off + sizeof(struct binder_ptr_cookie) > bwr.read_consumed) break;
                        struct binder_ptr_cookie pc;
                        memcpy(&pc, readbuf + off, sizeof(pc));
                        off += sizeof(pc);
                        sendPtrCookieAck(cmd == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE, pc.ptr, pc.cookie);
                        break;
                    }
                    case BR_RELEASE:
                    case BR_DECREFS: {
                        if (off + sizeof(struct binder_ptr_cookie) > bwr.read_consumed) break;
                        struct binder_ptr_cookie pc;
                        memcpy(&pc, readbuf + off, sizeof(pc));
                        off += sizeof(pc);
                        if (cmd == BR_RELEASE && on_drop) {
                            on_drop(ctx, static_cast<uintptr_t>(pc.ptr), static_cast<uintptr_t>(pc.cookie));
                        }
                        break;
                    }
                    case BR_TRANSACTION: {
                        if (off + sizeof(struct binder_transaction_data) > bwr.read_consumed) break;
                        struct binder_transaction_data tr;
                        memcpy(&tr, readbuf + off, sizeof(tr));
                        off += sizeof(tr);
                        const uint8_t* dptr = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(tr.data.ptr.buffer));
                        const binder_size_t* optr = reinterpret_cast<const binder_size_t*>(static_cast<uintptr_t>(tr.data.ptr.offsets));
                        HidlReader reader(dptr, static_cast<size_t>(tr.data_size), optr, static_cast<size_t>(tr.offsets_size));
                        HidlWriter reply;
                        bool send_reply = (tr.flags & TF_ONE_WAY) == 0;
                        if (on_txn) {
                            on_txn(ctx, &tr, &reader, &reply, &send_reply);
                        }
                        if ((tr.flags & TF_ONE_WAY) == 0 && send_reply && reply.ok()) {
                            sendReplySg(reply);
                        }
                        freeBuffer(tr.data.ptr.buffer);
                        break;
                    }
                    case BR_ERROR:
                        off += sizeof(int32_t);
                        break;
                    default:
                        break;
                }
            }
        }
    }

private:
    struct WorkerArgs {
        HwBinderTransport* self;
        void* ctx;
        TxnHandler on_txn;
        RefDropHandler on_drop;
    };

    static void* workerEntry(void* p) {
        WorkerArgs args = *static_cast<WorkerArgs*>(p);
        free(p);
        args.self->runLooper(args.ctx, args.on_txn, args.on_drop, false);
        return nullptr;
    }

    void sendUint32Cmd(uint32_t cmd) {
        struct binder_write_read bwr;
        memset(&bwr, 0, sizeof(bwr));
        bwr.write_buffer = reinterpret_cast<binder_uintptr_t>(&cmd);
        bwr.write_size = sizeof(cmd);
        ::ioctl(fd_, BINDER_WRITE_READ, &bwr);
    }

    void sendHandleCmd(uint32_t cmd, uint32_t handle) {
        struct {
            uint32_t cmd;
            uint32_t handle;
        } __attribute__((packed)) buf{cmd, handle};
        struct binder_write_read bwr;
        memset(&bwr, 0, sizeof(bwr));
        bwr.write_buffer = reinterpret_cast<binder_uintptr_t>(&buf);
        bwr.write_size = sizeof(buf);
        ::ioctl(fd_, BINDER_WRITE_READ, &bwr);
    }

    void sendPtrCookieAck(uint32_t cmd, binder_uintptr_t ptr, binder_uintptr_t cookie) {
        struct {
            uint32_t cmd;
            struct binder_ptr_cookie pc;
        } __attribute__((packed)) buf{cmd, {ptr, cookie}};
        struct binder_write_read bwr;
        memset(&bwr, 0, sizeof(bwr));
        bwr.write_buffer = reinterpret_cast<binder_uintptr_t>(&buf);
        bwr.write_size = sizeof(buf);
        ::ioctl(fd_, BINDER_WRITE_READ, &bwr);
    }

    void freeBuffer(binder_uintptr_t ptr) {
        struct {
            uint32_t cmd;
            binder_uintptr_t ptr;
        } __attribute__((packed)) buf{BC_FREE_BUFFER, ptr};
        struct binder_write_read bwr;
        memset(&bwr, 0, sizeof(bwr));
        bwr.write_buffer = reinterpret_cast<binder_uintptr_t>(&buf);
        bwr.write_size = sizeof(buf);
        ::ioctl(fd_, BINDER_WRITE_READ, &bwr);
    }

    void sendReplySg(const HidlWriter& reply) {
        struct {
            uint32_t cmd;
            struct binder_transaction_data_sg tr_sg;
        } __attribute__((packed)) buf;
        memset(&buf, 0, sizeof(buf));
        buf.cmd = BC_REPLY_SG;
        buf.tr_sg.transaction_data.data_size = reply.data_size();
        buf.tr_sg.transaction_data.offsets_size = reply.offsets_size();
        buf.tr_sg.transaction_data.data.ptr.buffer = reinterpret_cast<binder_uintptr_t>(reply.data());
        buf.tr_sg.transaction_data.data.ptr.offsets = reinterpret_cast<binder_uintptr_t>(reply.offsets());
        buf.tr_sg.buffers_size = reply.buffers_size();

        struct binder_write_read bwr;
        memset(&bwr, 0, sizeof(bwr));
        bwr.write_buffer = reinterpret_cast<binder_uintptr_t>(&buf);
        bwr.write_size = sizeof(buf);
        ::ioctl(fd_, BINDER_WRITE_READ, &bwr);
    }

    static constexpr size_t kMapSize = 1024u * 1024u;
    int fd_ = -1;
    void* mapped_ = nullptr;
    size_t max_threads_ = 2;
    size_t spawned_threads_ = 0;
    pthread_mutex_t mu_ = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_t client_mu_ = PTHREAD_MUTEX_INITIALIZER;
};
#endif // __ANDROID__

// Handle standard IBase@1.0 reserved HIDL transactions on a server object.
// Returns true if the transaction code was an IBase method.
inline bool handleIBaseTransaction(uint32_t code,
                                   const char* iface_desc,
                                   const char* const* chain,
                                   size_t chain_len,
                                   const uint8_t (*hashes)[32],
                                   size_t hash_count,
                                   int32_t pid,
                                   uintptr_t obj_ptr,
                                   HidlReader* reader,
                                   HidlWriter* reply,
                                   bool* out_send_reply) {
    switch (code) {
        case HIDL_INTERFACE_CHAIN_TRANSACTION:
            reader->enforceInterface(kIBaseDescriptor);
            reply->writeStatusOk();
            reply->writeHidlStringVec(chain, chain_len);
            *out_send_reply = true;
            return true;
        case HIDL_INTERFACE_DESCRIPTOR_TRANSACTION:
            reader->enforceInterface(kIBaseDescriptor);
            reply->writeStatusOk();
            reply->writeHidlString(iface_desc);
            *out_send_reply = true;
            return true;
        case HIDL_GET_HASH_CHAIN_TRANSACTION:
            reader->enforceInterface(kIBaseDescriptor);
            reply->writeStatusOk();
            reply->writeHidlVec(hashes, hash_count, 32);
            *out_send_reply = true;
            return true;
        case HIDL_PING_TRANSACTION:
            reader->enforceInterface(kIBaseDescriptor);
            reply->writeStatusOk();
            *out_send_reply = true;
            return true;
        case HIDL_DEBUG_TRANSACTION:
            reader->enforceInterface(kIBaseDescriptor);
            reply->writeStatusOk();
            *out_send_reply = true;
            return true;
        case HIDL_GET_DEBUG_INFO_TRANSACTION:
            reader->enforceInterface(kIBaseDescriptor);
            reply->writeStatusOk();
            reply->writeDebugInfo(pid, static_cast<uint64_t>(obj_ptr), 2 /* IS_64BIT */);
            *out_send_reply = true;
            return true;
        case HIDL_SET_HAL_INSTRUMENTATION_TRANSACTION:
        case HIDL_GET_SYSPROPS_CHANGED_TRANSACTION:
            *out_send_reply = false;
            return true;
        case HIDL_LINK_TO_DEATH_TRANSACTION:
        case HIDL_UNLINK_TO_DEATH_TRANSACTION:
            reader->enforceInterface(kIBaseDescriptor);
            reply->writeStatusOk();
            reply->writeBool(true);
            *out_send_reply = true;
            return true;
        default:
            return false;
    }
}

} // namespace rosemary_hw
