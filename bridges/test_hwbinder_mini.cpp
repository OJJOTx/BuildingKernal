#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "hwbinder_mini.h"

using namespace rosemary_hw;

static void test_acquire_wakelock_wire() {
    HidlWriter w;
    assert(w.writeInterfaceToken("android.system.suspend@1.0::ISystemSuspend"));
    assert(w.writeInt32(0));
    assert(w.writeHidlString("AudioMix"));
    assert(w.ok());

    // Interface token 42 bytes -> aligned 44 + 4 (int32) + 2*32 (2x binder_buffer_object 40B each = 80) = 128
    assert(w.offset_count() == 2);
    // WireHidlString = 16 B + "AudioMix\0" = 9 B -> align8(16) + align8(9) = 16 + 16 = 32
    assert(w.buffers_size() == 32);

    HidlReader rd(w.data(), w.data_size(), w.offsets(), w.offsets_size());
    assert(rd.enforceInterface("android.system.suspend@1.0::ISystemSuspend"));
    int32_t wl_type = -1;
    assert(rd.readInt32(&wl_type) && wl_type == 0);
    const char* name = nullptr;
    uint32_t len = 0;
    assert(rd.readHidlString(&name, &len));
    assert(len == 8);
    assert(strcmp(name, "AudioMix") == 0);
    assert(rd.remaining() == 0);
}

static void test_transmit_vec_and_freq_vec() {
    HidlWriter w;
    assert(w.writeInterfaceToken("android.hardware.ir@1.0::IConsumerIr"));
    assert(w.writeInt32(38000));
    const int32_t pat[4] = {9000, 4500, 560, 1690};
    assert(w.writeHidlVec(pat, 4, sizeof(int32_t)));
    assert(w.ok());
    assert(w.offset_count() == 2);
    // 16 (hidl_vec) + 16 (4 * int32_t) = 32
    assert(w.buffers_size() == 32);

    HidlReader rd(w.data(), w.data_size(), w.offsets(), w.offsets_size());
    assert(rd.enforceInterface("android.hardware.ir@1.0::IConsumerIr"));
    int32_t freq = 0;
    assert(rd.readInt32(&freq) && freq == 38000);
    const int32_t* elems = nullptr;
    uint32_t count = 0;
    assert(rd.readHidlVec(&elems, &count));
    assert(count == 4);
    assert(elems[0] == 9000 && elems[3] == 1690);
}

static void test_ibase_chain_and_hashes() {
    const uint8_t hashes[2][32] = {{0x33}, {0xec}};
    const char* const chain[2] = {
        "android.system.suspend@1.0::ISystemSuspend",
        kIBaseDescriptor,
    };
    HidlWriter reply;
    HidlWriter req;
    assert(req.writeInterfaceToken(kIBaseDescriptor));

    HidlReader rchain(req.data(), req.data_size());
    bool send_reply = false;
    assert(handleIBaseTransaction(HIDL_INTERFACE_CHAIN_TRANSACTION,
                                  chain[0],
                                  chain, 2,
                                  hashes, 2,
                                  1234, 0x1001u,
                                  &rchain, &reply, &send_reply));
    assert(send_reply);
    assert(reply.ok());
    // buffers: vec(16) + 2*hidl_string(32) + str0(align8(43)=48) + str1(align8(29)=32) = 128
    assert(reply.buffers_size() == 128);
    assert(reply.offset_count() == 4);

    // Check hashChain reply
    HidlWriter hreply;
    HidlReader rhash(req.data(), req.data_size());
    bool hsend = false;
    assert(handleIBaseTransaction(HIDL_GET_HASH_CHAIN_TRANSACTION,
                                  chain[0],
                                  chain, 2,
                                  hashes, 2,
                                  1234, 0x1001u,
                                  &rhash, &hreply, &hsend));
    assert(hsend && hreply.ok());
    HidlReader hrd(hreply.data(), hreply.data_size());
    int32_t status = -1;
    assert(hrd.readInt32(&status) && status == 0);
    struct H32 { uint8_t b[32]; };
    const H32* out_h = nullptr;
    uint32_t hcnt = 0;
    assert(hrd.readHidlVec(&out_h, &hcnt) && hcnt == 2);
    assert(out_h[0].b[0] == 0x33 && out_h[1].b[0] == 0xec);
}

static void test_strong_binder_token_roundtrip() {
    HidlWriter reply;
    assert(reply.writeStatusOk());
    assert(reply.writeStrongBinderLocal(0x2005u, 0x57414B45u));
    HidlReader rd(reply.data(), reply.data_size());
    int32_t status = -1;
    uint32_t h = 99;
    bool is_h = true;
    assert(rd.readInt32(&status) && status == 0);
    // Local binder has BINDER_TYPE_BINDER with non-zero pointer, which client readBinderHandle rejects
    assert(!rd.readBinderHandle(&h, &is_h));
    assert(!is_h);

    HidlWriter null_reply;
    assert(null_reply.writeStatusOk());
    assert(null_reply.writeNullBinder());
    HidlReader rd_null(null_reply.data(), null_reply.data_size());
    assert(rd_null.readInt32(&status) && status == 0);
    is_h = true;
    assert(rd_null.readBinderHandle(&h, &is_h));
    assert(!is_h && h == 0);
}

int main() {
    test_acquire_wakelock_wire();
    test_transmit_vec_and_freq_vec();
    test_ibase_chain_and_hashes();
    test_strong_binder_token_roundtrip();
    printf("All hwbinder_mini wire unit tests PASSED.\n");
    return 0;
}
