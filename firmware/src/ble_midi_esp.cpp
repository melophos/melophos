#include "ble_midi_esp.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include <atomic>

#include "kv_nvs.h"

namespace melophos {

namespace {

const char *kServiceUuid = "03B80E5A-EDE8-4B33-A751-6CE34EC4C700";
const char *kCharacteristicUuid = "7772E5DB-3868-4112-A1A9-F2669D106BF3";

// the radio callbacks run on the NimBLE task. They only queue what happened:
// the main loop applies it, so the link state and the guide lights keep one
// thread of control. The owner's commands come from the main loop itself and
// call the link directly, so they cannot be lost to a full queue
enum class Evt : uint8_t { Connect, Disconnect, Subscribe, Unsubscribe, Data, Encrypted };
struct Item {
    Evt type;
    uint8_t length;
    uint16_t handle;
    uint8_t addr[7];  // the identity address (6 bytes as the stack gives them) and its type
    uint8_t data[64];
};

QueueHandle_t queue = nullptr;
// events the full queue turned away, counted on the radio task and read by the main loop
std::atomic<uint32_t> droppedEvents{0};
NimBLEServer *serverPtr = nullptr;
NimBLECharacteristic *characteristic = nullptr;
NvsStore store;
const char *kAcceptedKey = "ble_ok";  // the accepted devices, as text. Not a secret: addresses only

PeerAddr toPeer(const uint8_t *a) {
    PeerAddr p;
    memcpy(p.bytes, a, 6);
    p.type = a[6];
    return p;
}
PeerAddr toPeer(const NimBLEAddress &a) {
    PeerAddr p;
    memcpy(p.bytes, a.getVal(), 6);
    p.type = a.getType();
    return p;
}
NimBLEAddress toNim(const PeerAddr &p) {
    return NimBLEAddress(p.bytes, p.type);
}
void fill(Item &item, const NimBLEAddress &a) {
    memcpy(item.addr, a.getVal(), 6);
    item.addr[6] = a.getType();
}

void post(Evt type, uint16_t handle, const uint8_t *data = nullptr, size_t length = 0, const NimBLEAddress *address = nullptr) {
    Item item{};
    item.type = type;
    item.handle = handle;
    item.length = (uint8_t)(length > sizeof item.data ? sizeof item.data : length);  // a longer write is cut, never overrun
    if (data && item.length) {
        memcpy(item.data, data, item.length);
    }
    if (address) {
        fill(item, *address);
    }
    if (xQueueSend(queue, &item, 0) != pdTRUE) {
        droppedEvents.fetch_add(1, std::memory_order_relaxed);  // the next poll checks the links against the stack
    }
}

class ServerEvents : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer *, NimBLEConnInfo &info) override {
        // the stack's idea of "bonded" proves nothing: the hub keeps its own list of accepted devices (blemidi.h)
        NimBLEAddress id = info.getIdAddress();
        post(Evt::Connect, info.getConnHandle(), nullptr, 0, &id);
        if (info.isEncrypted()) {
            post(Evt::Encrypted, info.getConnHandle(), nullptr, 0, &id);
        }
    }
    void onDisconnect(NimBLEServer *, NimBLEConnInfo &info, int) override { post(Evt::Disconnect, info.getConnHandle()); }
    void onAuthenticationComplete(NimBLEConnInfo &info) override {
        if (info.isEncrypted() && info.isBonded()) {
            NimBLEAddress id = info.getIdAddress();  // after pairing this is the identity address
            post(Evt::Encrypted, info.getConnHandle(), nullptr, 0, &id);
        }
    }
};

class CharacteristicEvents : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &info) override {
        NimBLEAttValue value = c->getValue();
        post(Evt::Data, info.getConnHandle(), value.data(), value.length());
    }
    void onSubscribe(NimBLECharacteristic *, NimBLEConnInfo &info, uint16_t subValue) override {
        post(subValue & 1 ? Evt::Subscribe : Evt::Unsubscribe, info.getConnHandle());
    }
};

class NimblePort : public BlePort {
    bool startRefusedSaid = false;

   public:
    // both are true when the stack was already in that state (NimBLE treats it as done)
    bool startAdvertising() override {
        bool ok = NimBLEDevice::startAdvertising();
        // the link asks again on every pass while the stack refuses, so the line is printed once per run of
        // refusals rather than on every pass
        if (!ok && !startRefusedSaid) {
            Serial.println("ble: the stack refused to start the advert, so hosts cannot find the hub. The hub keeps asking");
        }
        startRefusedSaid = !ok;
        return ok;
    }
    bool stopAdvertising() override { return NimBLEDevice::stopAdvertising(); }
    bool notify(uint16_t handle, const uint8_t *data, size_t length) override {
        // BLE_HS_CONN_HANDLE_NONE (0xFFFF) would make NimBLE send to every connection, so only a real handle
        // goes through
        if (characteristic == nullptr || handle > BleMidiLink::kMaxHandle) {
            return false;
        }
        return characteristic->notify(data, length, handle);
    }
    // takes the host lock inside NimBLE, so it is safe from the main loop while the radio task runs
    bool linkUp(uint16_t handle) override { return ble_gap_conn_find(handle, nullptr) == 0; }
    void endLink(uint16_t handle) override {
        if (serverPtr != nullptr) {
            serverPtr->disconnect(handle);  // ble_gap_terminate. A link already gone counts as done
        }
    }
    // NimBLE-Arduino 2.5.2 has no locked call that lists the connections (ble_gap_conn_foreach_handle is not
    // in its headers and needs a lock that is private), so every handle is asked about once through
    // ble_gap_conn_find, which locks. It runs only after events were lost
    size_t links(BleLinkInfo *out, size_t cap) override {
        size_t n = 0;
        for (uint32_t h = 0; h <= BleMidiLink::kMaxHandle && n < cap; h++) {
            ble_gap_conn_desc desc;
            if (ble_gap_conn_find((uint16_t)h, &desc) != 0) {
                continue;
            }
            out[n].handle = (uint16_t)h;
            out[n].encrypted = desc.sec_state.encrypted && desc.sec_state.bonded;
            out[n].id = toPeer(NimBLEAddress(desc.peer_id_addr));
            n++;
        }
        return n;
    }
};

NimblePort port;
GuideSet *guideSet = nullptr;
BleMidiLink *link = nullptr;
ServerEvents serverEvents;
CharacteristicEvents characteristicEvents;

}  // namespace

void BleMidiService::begin(GuideSet &guides) {
    guideSet = &guides;
    static BleMidiLink theLink(port, guides);
    // link stays null until the stack is up, so a command before then (or after a failed start) says so
    // instead of reaching a stack that is not there
    BleMidiLink *ready = &theLink;
    queue = xQueueCreate(16, sizeof(Item));
    if (queue == nullptr) {
        Serial.println("ble: no memory for the event queue, so Bluetooth MIDI is off");
        return;
    }
    if (!NimBLEDevice::init(kBleName)) {
        Serial.println("ble: the Bluetooth stack did not start, so Bluetooth MIDI is off");
        return;
    }
    // bonding with encryption and no pass key (the hub has no screen or keys): Secure Connections, bond stored
    NimBLEDevice::setSecurityAuth(true, false, true);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
    NimBLEServer *server = NimBLEDevice::createServer();
    serverPtr = server;
    server->setCallbacks(&serverEvents);
    NimBLEService *service = server->createService(kServiceUuid);
    characteristic = service->createCharacteristic(
        kCharacteristicUuid,
        NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::WRITE_ENC | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::NOTIFY);  // reads and writes need an encrypted link
    characteristic->setCallbacks(&characteristicEvents);
    if (!server->start()) {  // starts the services as well
        Serial.println("ble: the MIDI service could not be started, so hosts may connect but find no MIDI port");
    }
    NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
    // the flags and the 128 bit UUID leave no room for the name in the 31 byte advert (blemidi.h), so the
    // name goes in the scan response. Both packets are built here and handed over whole, so every step has a
    // result to check: NimBLE's own setName and addServiceUUID choose the packet themselves and in 2.5.2
    // getScanData() returns the advert, so where the name landed could not be read back
    advertising->enableScanResponse(true);  // returns nothing. Kept so a restart of the host sets both again
    NimBLEAdvertisementData advert;
    NimBLEAdvertisementData scanResponse;
    bool advertOk = advert.setFlags(BLE_HS_ADV_F_DISC_GEN) && advert.addServiceUUID(kServiceUuid) &&
                    scanResponse.setName(kBleName) && advert.getPayload().size() == kBleAdvertBytes &&
                    scanResponse.getPayload().size() == kBleScanResponseBytes && advertising->setAdvertisementData(advert) &&
                    advertising->setScanResponseData(scanResponse);
    if (!advertOk) {
        Serial.println("ble: the advert could not be set up, so hosts may not find the hub or may list it without its name");
    }
    // the accepted list comes from storage. Every bond the stack holds that is not on it is deleted now
    char text[AcceptedPeers::kTextMax + 8];
    size_t length = 0;
    if (store.get(kAcceptedKey, text, sizeof text - 1, length)) {
        text[length] = '\0';
        ready->accepted().fromText(text);
    }
    PeerAddr bonds[8];
    size_t nb = 0;
    for (int i = 0; i < NimBLEDevice::getNumBonds() && nb < 8; i++) {
        bonds[nb++] = toPeer(NimBLEDevice::getBondedAddress(i));
    }
    ready->auditBonds(bonds, nb);
    ready->begin();  // advertises: nothing is connected yet
    link = ready;
}

void BleMidiService::poll() {
    if (queue == nullptr || link == nullptr) {
        return;
    }
    // the queue drops events when it is full. The count is read before the drain: after a loss the writes in the
    // queue may come from a stranger who took a known handle, so none is applied until the reconcile below has
    // compared the links with the stack. The connection events are still applied first, because the queued ones
    // are older than the lost ones and a reconcile ahead of them would end a link whose connect is only waiting
    uint32_t lost = droppedEvents.exchange(0, std::memory_order_relaxed);
    Item item;
    while (xQueueReceive(queue, &item, 0) == pdTRUE) {
        switch (item.type) {
            case Evt::Connect: {
                uint32_t now = millis();  // one reading for the decision and for the time left that is printed
                BleMidiLink::Peer peer = link->onPeerConnect(item.handle, toPeer(item.addr), now);
                if (peer == BleMidiLink::Peer::Refused) {
                    if (serverPtr != nullptr) {
                        serverPtr->disconnect(item.handle);  // not on the list and pairing is closed
                    }
                } else if (peer == BleMidiLink::Peer::Waiting) {
                    // the window counts from `ble pair`, not from this connect, so the time left is read from it
                    Serial.printf("ble: a new device %s wants to pair. If that is you send 'ble accept' before the pairing window "
                                  "closes in %lu s\n",
                                  NimBLEAddress(item.addr, item.addr[6]).toString().c_str(),
                                  (unsigned long)link->pairingSecondsLeft(now));
                }
                break;
            }
            case Evt::Encrypted:
                link->onPeerIdentity(item.handle, toPeer(item.addr));
                link->onPeerEncrypted(item.handle);
                break;
            case Evt::Disconnect:
                link->onPeerDisconnect(item.handle);
                break;
            case Evt::Subscribe:
                link->onPeerSubscribe(item.handle, true);  // a waiting device's choice is kept for its accept
                break;
            case Evt::Unsubscribe:
                link->onPeerSubscribe(item.handle, false);
                break;
            case Evt::Data:
                if (lost == 0) {
                    link->onPeerReceive(item.handle, item.data, item.length, millis());
                }
                break;
        }
    }
    // after a drop the link is compared with what the stack holds. On every pass a lost disconnect is found by
    // asking the stack about the links it counts on
    if (lost > 0) {
        Serial.printf("ble: %lu radio events were lost because the queue was full. The links are checked against the stack\n",
                      (unsigned long)lost);
        link->onEventsDropped(lost);
    }
    link->reconcile();
    link->checkLinks();
    uint16_t waitingBefore = link->waitingHandle();
    if (link->expireWaiting(millis())) {
        if (serverPtr != nullptr) {
            serverPtr->disconnect(waitingBefore);
        }
        Serial.println("ble: the waiting device was not accepted in time and was forgotten");
    }
    link->tick(millis());  // closes a pairing window whose time is up and retries a refused advert change
    // a bond that is not on the accepted list goes at once (by identity address, whatever its type)
    PeerAddr gone;
    while (link->takeBondToDelete(gone)) {
        NimBLEDevice::deleteBond(toNim(gone));
    }
    if (link->takeAcceptedChanged()) {
        char text[AcceptedPeers::kTextMax + 8];
        link->accepted().toText(text, sizeof text);
        store.put(kAcceptedKey, text, strlen(text));
    }
    link->pump();
}

bool BleMidiService::openPairing() {
    if (link == nullptr) {
        return false;  // Bluetooth did not start: the caller says so
    }
    link->openPairing(millis());
    return true;
}

bool BleMidiService::acceptWaiting() {
    if (link == nullptr) {
        Serial.println("ble: Bluetooth did not start, so there is no device to accept");
        return false;
    }
    bool accepted = link->acceptWaiting();
    Serial.println(accepted ? "ble: the device is accepted" : "ble: no device is waiting");
    return accepted;
}

void BleMidiService::forgetAccepted() {
    if (link == nullptr) {
        return;  // Bluetooth did not start: the stack holds nothing to forget this run
    }
    link->forgetAccepted();
    NimBLEDevice::deleteAllBonds();
}

void BleMidiService::sendPlayed(const NoteEvent &event) {
    if (link) {
        link->queueOut(event);
    }
}

bool BleMidiService::connected() const {
    return link != nullptr && link->connected();
}

bool BleMidiService::active() const {
    return link != nullptr && link->active();
}

}  // namespace melophos
