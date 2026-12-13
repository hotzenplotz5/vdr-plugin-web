#pragma once
#include <stdint.h>

// Optional in-process VDR service. The opaque lease is compared only,
// never dereferenced or transferred across processes.
#define VDRWEB_HBBTV_RECEIVER_V1 "VdrWeb::HbbtvReceiver-v1"
struct VdrWebHbbtvReceiverV1 {
    uint32_t size;
    int32_t deviceIndex; // -1 releases the binding
    const void *lease;
    char channelId[64];
};
