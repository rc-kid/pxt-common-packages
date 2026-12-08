// This file is core/hf2.h with a bigger HF2 buffer for the flash mode in this package's hf2.cpp (marked 'flash
// mode'). Keep it in sync with core/hf2.h; see UPSTREAMING.md.
#ifndef DEVICE_HF2_H
#define DEVICE_HF2_H

#if CONFIG_ENABLED(DEVICE_USB)

#include "HID.h"
#include "uf2hid.h"

// flash mode: 268 for WRITE_FLASH_PAGE (8-byte header, 4-byte address, 256-byte page); with 260 the command trips
// usb_assert in the USB interrupt and the board hangs, next largest are JD packets (260)
#define HF2_BUF_SIZE 268

typedef struct {
    uint16_t size;
    uint8_t serial;
    union {
        uint8_t buf[HF2_BUF_SIZE];
        uint32_t buf32[HF2_BUF_SIZE / 4];
        uint16_t buf16[HF2_BUF_SIZE / 2];
        HF2_Command cmd;
        HF2_Response resp;
    };
} HF2_Buffer;

struct HF2_PendingWrite {
    HF2_PendingWrite *next;
    uint16_t size;
    uint8_t flag;
    uint8_t _reserved;
    uint8_t data[0];
};

class HF2 : public CodalUSBInterface {
    bool gotSomePacket;
    bool ctrlWaiting;
    uint32_t lastExchange;

#ifdef USB_EP_FLAG_ASYNC
    HF2_PendingWrite *pendingWrite;
    int pendingWriteSize;
    int pendingWritePtr;
#endif

  public:
    HF2_Buffer &pkt;

    bool useHID;

    int sendResponse(int size);
    int recv();
    int sendResponseWithData(const void *data, int size);
    int sendEvent(uint32_t evId, const void *data, int size);
    void sendBuffer(uint8_t flag, const void *data, unsigned size, uint32_t prepend = -1);
    void pokeSend();

    HF2(HF2_Buffer &pkt);
    virtual int endpointRequest();
    virtual int stdRequest(UsbEndpointIn &ctrl, USBSetup &setup);
    virtual const InterfaceInfo *getInterfaceInfo();
    int sendSerial(const void *data, int size, int isError = 0);

    virtual bool enableWebUSB() { return !useHID; }
};

class DummyIface : public CodalUSBInterface {
  public:
    virtual const InterfaceInfo *getInterfaceInfo();
};

#endif

#endif
