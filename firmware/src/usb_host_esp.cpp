#include "usb_host_esp.h"

#include <sdkconfig.h>

#include "melophos_config.h"

#if defined(CONFIG_IDF_TARGET_ESP32S3)

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <usb/usb_host.h>

#include "hal.h"
#include "midi.h"
#include "usbhost.h"

namespace melophos {

namespace {

// everything the USB tasks tell the main loop travels through this queue, so
// the state machine and the note bus each keep a single thread of control
enum class Msg : uint8_t { Attached, Detached, Opened, Data, Lost };
struct Item {
    Msg type;
    uint8_t length;
    uint8_t data[64];
};

QueueHandle_t queue = nullptr;
usb_host_client_handle_t client = nullptr;
usb_device_handle_t device = nullptr;
usb_transfer_t *transfer = nullptr;
uint8_t openAddress = 0;
uint8_t inEndpoint = 0;
uint8_t claimedInterface = 0xFF;
// both are touched only on the client task, where the transfer callback also runs (from
// usb_host_client_handle_events)
bool inFlight = false;  // the transfer is queued on the IN endpoint and only its callback hands it back
bool stopping = false;  // a teardown has begun, so the callback must not queue the transfer again
bool gone = false;      // the library reported the open device gone (DEV_GONE)
uint32_t releaseSince = 0;  // when the current teardown first had to wait, 0 when none is waiting
bool releaseWarned = false;
volatile bool vbusOn = false;  // set on the main task with the enable pin
volatile bool wantOpen = false;
volatile bool wantRelease = false;

void post(Msg type, const uint8_t *data = nullptr, size_t length = 0) {
    Item item{};
    item.type = type;
    item.length = (uint8_t)(length > sizeof item.data ? sizeof item.data : length);
    if (data && item.length) {
        memcpy(item.data, data, item.length);
    }
    xQueueSend(queue, &item, 0);  // a full queue drops the packet: the bus would have dropped it anyway
}

void onTransfer(usb_transfer_t *t) {
    if (t->status == USB_TRANSFER_STATUS_COMPLETED && t->actual_num_bytes > 0) {
        // a transfer holds whole 4 byte packets, at most 64 bytes of them
        post(Msg::Data, t->data_buffer, (size_t)t->actual_num_bytes);
    }
    // a teardown, a flush or a device that has gone: the transfer has been handed back and stays idle
    if (stopping || t->status == USB_TRANSFER_STATUS_NO_DEVICE || t->status == USB_TRANSFER_STATUS_CANCELED) {
        inFlight = false;
        return;
    }
    // a STALL or any other error leaves the pipe halted, so a resubmit would be refused: the stream is lost and
    // the state machine handles it as an unplug instead of staying Ready with no notes
    if (t->status != USB_TRANSFER_STATUS_COMPLETED) {
        inFlight = false;
        post(Msg::Lost);
        return;
    }
    inFlight = usb_host_transfer_submit(t) == ESP_OK;
    if (!inFlight) {
        post(Msg::Lost);
    }
}

// ESP-IDF 4.4.7 refuses to release an interface while its endpoint still holds a transfer, refuses to close a
// device with an interface claimed and frees a transfer without checking that it is idle. Its callback runs only
// from usb_host_client_handle_events, so the teardown handles events until that callback has run, as the
// library's own disconnect test client waits for every transfer callback before it releases and closes.
// Most teardowns come with VBUS cut. The library halts and flushes the pipe of a device that leaves (usbh.c), so
// the first 200 ms only handle events. A halt from here waits with no time-out in 4.4.7 and may never wake if
// the channel errors as the device goes, so it is asked only of a device still powered and present.
// Returns false and keeps whatever is left if a step did not finish, so the next pass tries again: freeing a
// queued transfer would corrupt the heap
bool releaseDevice() {
    stopping = true;
    for (int i = 0; i < 10 && inFlight; i++) {
        usb_host_client_handle_events(client, pdMS_TO_TICKS(20));
    }
    if (inFlight && device != nullptr && inEndpoint != 0 && vbusOn && !gone) {
        usb_host_endpoint_halt(device, inEndpoint);
        usb_host_endpoint_flush(device, inEndpoint);
        for (int i = 0; i < 25 && inFlight; i++) {
            usb_host_client_handle_events(client, pdMS_TO_TICKS(20));
        }
    }
    if (inFlight) {
        return false;
    }
    if (device != nullptr && claimedInterface != 0xFF) {
        if (usb_host_interface_release(client, device, claimedInterface) != ESP_OK) {
            return false;
        }
        claimedInterface = 0xFF;
    }
    if (device != nullptr) {
        if (usb_host_device_close(client, device) != ESP_OK) {
            return false;
        }
        device = nullptr;
    }
    if (transfer != nullptr) {
        usb_host_transfer_free(transfer);  // idle now: its callback has run or it was never queued
        transfer = nullptr;
    }
    inEndpoint = 0;
    return true;
}

// opens the new device and starts reading its MIDI IN endpoint. The descriptor walk and what each outcome
// means live in usbhost (scanMidiEndpoint, UsbOpen) and are tested on the host
UsbOpen openMidiDevice() {
    stopping = false;
    inFlight = false;
    gone = false;
    if (usb_host_device_open(client, openAddress, &device) != ESP_OK) {
        device = nullptr;
        return UsbOpen::Failed;
    }
    const usb_config_desc_t *config = nullptr;
    if (usb_host_get_active_config_descriptor(device, &config) != ESP_OK || config == nullptr) {
        releaseDevice();
        return UsbOpen::Failed;
    }
    UsbMidiEndpoint endpoint;
    UsbOpen found = scanMidiEndpoint(reinterpret_cast<const uint8_t *>(config), config->wTotalLength, endpoint);
    if (found != UsbOpen::Midi) {
        releaseDevice();
        return found;  // NotMidi: a device without a MIDI streaming interface. Failed: damaged descriptors
    }
    inEndpoint = endpoint.address;
    if (usb_host_interface_claim(client, device, endpoint.interfaceNumber, 0) != ESP_OK) {
        releaseDevice();
        return UsbOpen::Failed;
    }
    claimedInterface = endpoint.interfaceNumber;
    uint16_t maxPacket = endpoint.maxPacket;
    size_t size = maxPacket;  // 8, 16, 32 or 64: the walk takes no other size, so no transfer divides by zero
    if (usb_host_transfer_alloc(size, 0, &transfer) != ESP_OK) {
        releaseDevice();
        return UsbOpen::Failed;
    }
    transfer->device_handle = device;
    transfer->bEndpointAddress = inEndpoint;
    transfer->num_bytes = (int)size;
    transfer->callback = onTransfer;
    if (usb_host_transfer_submit(transfer) != ESP_OK) {
        releaseDevice();
        return UsbOpen::Failed;
    }
    inFlight = true;
    return UsbOpen::Midi;
}

void clientEvent(const usb_host_client_event_msg_t *msg, void *) {
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        openAddress = msg->new_dev.address;
        post(Msg::Attached);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        gone = true;
        wantRelease = true;
        post(Msg::Detached);
    }
}

void libraryTask(void *) {
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

void clientTask(void *) {
    for (;;) {
        usb_host_client_handle_events(client, pdMS_TO_TICKS(20));
        if (wantRelease) {
            wantRelease = false;
            if (releaseDevice()) {
                releaseSince = 0;
                releaseWarned = false;
            } else {
                wantRelease = true;  // the transfer has not come back yet: try again next pass
                uint32_t now = millis();
                if (releaseSince == 0) {
                    releaseSince = now ? now : 1;
                } else if (!releaseWarned && now - releaseSince > 5000) {
                    releaseWarned = true;
                    Serial.println("usb: teardown still waiting for the keyboard's transfer after 5 s");
                }
            }
        }
        // a device is opened only once the last one has fully gone, so nothing still queued is overwritten. If
        // that takes too long the state machine's 3 s time-out counts it as a failure
        if (wantOpen && device == nullptr && transfer == nullptr) {
            wantOpen = false;
            uint8_t result = (uint8_t)openMidiDevice();
            post(Msg::Opened, &result, 1);
        }
    }
}

class EspPower : public UsbPower {
   public:
    void setVbus(bool on) override {
        digitalWrite(PIN_HOST_EN, on ? HIGH : LOW);
        vbusOn = on;
    }
};

class EspPort : public UsbHostPort {
   public:
    void beginEnumeration() override { wantOpen = true; }
    void release() override { wantRelease = true; }
};

class ArduinoClock : public Clock {
   public:
    uint32_t nowMs() const override { return millis(); }
};

ArduinoClock hostClock;
EspPower power;
EspPort port;
UsbHostFsm fsm(hostClock, power, port);
UsbMidiParser parser;
NoteBus *noteBus = nullptr;
bool started = false;
volatile bool wantAllowed = true;
UsbState shown = UsbState::Off;
UsbOpen opened = UsbOpen::Failed;  // how the last open ended, so a refusal can say why

// one short line on the console for each state change, so a bring-up run shows what the port did and why. The
// state machine itself stays silent and is tested on the host
void note() {
    UsbState now = fsm.state();
    if (now == shown) {
        return;
    }
    shown = now;
    switch (now) {
        case UsbState::Off:
            Serial.println("usb: port off, no usable DC supply");
            break;
        case UsbState::Waiting:
            Serial.println("usb: VBUS on, waiting for a keyboard");
            break;
        case UsbState::Enumerating:
            opened = UsbOpen::Failed;  // a time-out or a drop-off before the open ends is a failure too
            Serial.println("usb: device attached, opening it");
            break;
        case UsbState::Ready:
            Serial.println("usb: keyboard streaming");
            break;
        case UsbState::PowerCycle:
            Serial.printf("usb: power cycle, VBUS off for %lu ms\n", (unsigned long)fsm.offMs());
            break;
        case UsbState::Rejected:
            if (opened == UsbOpen::NotMidi) {
                Serial.println("usb: refused, not a MIDI keyboard. VBUS stays on for the next device");
            } else {
                Serial.printf("usb: %u failures in a row, resting with VBUS on until the next device\n",
                              (unsigned)UsbHostFsm::kMaxEnumFailures);
            }
            break;
        case UsbState::Overcurrent:
            Serial.printf("usb: overcurrent %u of %u, VBUS off for %lu s\n", (unsigned)fsm.overcurrents(),
                          (unsigned)UsbHostFsm::kMaxOvercurrent,
                          (unsigned long)(UsbHostFsm::kOvercurrentCoolMs / 1000));
            break;
        case UsbState::Latched:
            Serial.printf("usb: overcurrent %u times in a row, port latched off until a restart\n",
                          (unsigned)UsbHostFsm::kMaxOvercurrent);
            break;
    }
}

}  // namespace

void UsbMidiHost::begin(NoteBus &bus) {
    noteBus = &bus;
    pinMode(PIN_HOST_EN, OUTPUT);
    digitalWrite(PIN_HOST_EN, LOW);
    pinMode(PIN_HOST_FAULT, INPUT);  // R16 pulls it high: low means a fault
    queue = xQueueCreate(32, sizeof(Item));
    usb_host_config_t config = {};
    config.skip_phy_setup = false;
    config.intr_flags = ESP_INTR_FLAG_LEVEL1;
    if (queue == nullptr || usb_host_install(&config) != ESP_OK) {
        return;
    }
    usb_host_client_config_t clientConfig = {};
    clientConfig.is_synchronous = false;
    clientConfig.max_num_event_msg = 8;
    clientConfig.async.client_event_callback = clientEvent;
    clientConfig.async.callback_arg = nullptr;
    if (usb_host_client_register(&clientConfig, &client) != ESP_OK) {
        return;
    }
    xTaskCreate(libraryTask, "usb-lib", 4096, nullptr, 5, nullptr);
    xTaskCreate(clientTask, "usb-client", 4096, nullptr, 5, nullptr);
    fsm.begin();
    started = true;
}

bool UsbMidiHost::available() const {
    return started && fsm.streaming();
}

void UsbMidiHost::setPowerAllowed(bool allowed) {
    wantAllowed = allowed;  // applied in poll(), on the thread that owns the state machine
}

void UsbMidiHost::poll() {
    if (!started) {
        return;
    }
    fsm.setPowerAllowed(wantAllowed);
    note();
    // the switch pulls the line low on a fault and lets it go once VBUS is off: the state machine counts it once
    fsm.onFaultLine(digitalRead(PIN_HOST_FAULT) == LOW);
    note();
    BusSink sink(*noteBus);
    Item item;
    while (xQueueReceive(queue, &item, 0) == pdTRUE) {
        switch (item.type) {
            case Msg::Attached:
                fsm.onDeviceAttached();
                break;
            case Msg::Detached:
                fsm.onDeviceDetached();
                break;
            case Msg::Opened:
                if (item.length == 1 && item.data[0] <= (uint8_t)UsbOpen::Failed) {
                    if (fsm.state() == UsbState::Enumerating) {
                        opened = (UsbOpen)item.data[0];  // a late answer to an open already given up on is not kept
                    }
                    // a failed open retries, only a device with no MIDI is refused
                    fsm.onOpened((UsbOpen)item.data[0]);
                }
                break;
            case Msg::Lost:
                fsm.onStreamLost();  // the keyboard is there but its notes stopped
                break;
            case Msg::Data:
                if (fsm.streaming()) {
                    parser.feedTransfer(item.data, item.length, millis(), sink);
                }
                break;
        }
        note();
    }
    fsm.tick();
    note();
}

}  // namespace melophos

#else

namespace melophos {

void UsbMidiHost::begin(NoteBus &) {}
void UsbMidiHost::poll() {}
bool UsbMidiHost::available() const {
    return false;
}
void UsbMidiHost::setPowerAllowed(bool) {}

}  // namespace melophos

#endif
