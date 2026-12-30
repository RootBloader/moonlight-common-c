// Tests for the input queue in InputStream.c. The control stream, crypto and
// sockets are stubs, so nothing reaches the network. It needs POSIX threads.
// From the repository root:
//
//   cc -g -std=gnu11 -DHAS_SOCKLEN_T -Isrc -Ienet/include
//      tests/InputStreamTest.c src/InputStream.c src/LinkedBlockingQueue.c
//      src/Platform.c -lpthread -o /tmp/InputStreamTest && /tmp/InputStreamTest
//
// Run it again with -fsanitize=address, since a write to a freed packet can go
// unnoticed without it. -fsanitize=thread checks the locking.

#include "Limelight-internal.h"

#include <stdio.h>

#define KEY_FILLER 0x41
#define KEY_MARKER 0x42
#define MAX_RECORDED 256
#define WAIT_LIMIT_MS 5000

int AppVersionQuad[4] = { 7, 1, 431, -1 };
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
uint32_t SunshineFeatureFlags = LI_FF_CONTROLLER_TOUCH_EVENTS;
struct sockaddr_storage RemoteAddr;
SOCKADDR_LEN AddrLen;

typedef union {
    NV_INPUT_HEADER header;
    NV_KEYBOARD_PACKET keyboard;
    NV_MULTI_CONTROLLER_PACKET controller;
    NV_REL_MOUSE_MOVE_PACKET mouse;
    SS_CONTROLLER_MOTION_PACKET motion;
} WIRE_PACKET;

static pthread_mutex_t wireMutex = PTHREAD_MUTEX_INITIALIZER;
static WIRE_PACKET wire[MAX_RECORDED];
static int wireCount;
static int markersSent;
static bool gateClosed;
static bool senderAtGate;
static bool failSends;
static bool terminated;
static int failures;

#define CHECK(x) do { \
    if (!(x)) { \
        printf("  %s:%d: failed: %s\n", __func__, __LINE__, #x); \
        failures++; \
    } \
} while (0)

// Stub control stream. Records each packet, and holds the input thread here
// while the gate is closed so a test can fill the queue behind it.
int sendInputPacketOnControlStream(unsigned char* data, unsigned int length, uint8_t channelId, uint32_t flags, bool moreData) {
    int result;

    pthread_mutex_lock(&wireMutex);
    while (gateClosed) {
        senderAtGate = true;
        pthread_mutex_unlock(&wireMutex);
        usleep(100);
        pthread_mutex_lock(&wireMutex);
    }
    senderAtGate = false;

    if (failSends) {
        result = -1;
    }
    else {
        WIRE_PACKET packet = { 0 };
        memcpy(&packet, data, length < sizeof(packet) ? length : sizeof(packet));
        if (packet.header.magic == LE32(KEY_DOWN_EVENT_MAGIC) &&
                ((uint16_t)LE16(packet.keyboard.keyCode) & 0xFF) == KEY_MARKER) {
            markersSent++;
        }
        else if (wireCount < MAX_RECORDED) {
            wire[wireCount++] = packet;
        }
        result = 0;
    }
    pthread_mutex_unlock(&wireMutex);
    return result;
}

void flushInputOnControlStream(void) {}
bool isControlDataInTransit(void) { return false; }

PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(unsigned char replayWindowCount) { return NULL; }
void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT ctx) {}
bool PltEncryptMessage(PPLT_CRYPTO_CONTEXT ctx, int algorithm, int flags,
                       unsigned char* key, int keyLength, unsigned char* iv, int ivLength,
                       unsigned char* tag, int tagLength, unsigned char* inputData, int inputDataLength,
                       unsigned char* outputData, int* outputDataLength) { return false; }

SOCKET connectTcpSocket(struct sockaddr_storage* dstaddr, SOCKADDR_LEN addrlen, unsigned short port, int timeoutSec) { return INVALID_SOCKET; }
int enableNoDelay(SOCKET s) { return 0; }
void shutdownTcpSocket(SOCKET s) {}
void closeSocket(SOCKET s) {}
int initializePlatformSockets(void) { return 0; }
void cleanupPlatformSockets(void) {}
void enterLowLatencyMode(void) {}
void exitLowLatencyMode(void) {}
int enet_initialize(void) { return 0; }
void enet_deinitialize(void) {}

static void onConnectionTerminated(int errorCode) {
    pthread_mutex_lock(&wireMutex);
    terminated = true;
    pthread_mutex_unlock(&wireMutex);
}

static void onLogMessage(const char* format, ...) {}
LiLogMessage LogMessageCb = onLogMessage;

static bool waitForFlag(const bool* flag) {
    for (int i = 0; i < WAIT_LIMIT_MS; i++) {
        pthread_mutex_lock(&wireMutex);
        bool set = *flag;
        pthread_mutex_unlock(&wireMutex);
        if (set) {
            return true;
        }
        usleep(1000);
    }
    return false;
}

static void setGate(bool closed) {
    pthread_mutex_lock(&wireMutex);
    gateClosed = closed;
    pthread_mutex_unlock(&wireMutex);
}

static int sendKey(short keyCode) {
    return LiSendKeyboardEvent(keyCode, KEY_ACTION_DOWN, 0);
}

static int sendPad(uint8_t number, int buttonFlags, short leftStickX) {
    return LiSendMultiControllerEvent(number, 0x1, buttonFlags, 0, 0, leftStickX, 0, 0, 0);
}

// Waits until everything queued before this call has been sent
static void drain(void) {
    pthread_mutex_lock(&wireMutex);
    int before = markersSent;
    pthread_mutex_unlock(&wireMutex);

    bool queued = false;
    for (int i = 0; i < WAIT_LIMIT_MS; i++) {
        // The queue can still be full
        queued = queued || sendKey(KEY_MARKER) == 0;

        pthread_mutex_lock(&wireMutex);
        bool sent = markersSent != before;
        pthread_mutex_unlock(&wireMutex);
        if (sent) {
            return;
        }
        usleep(1000);
    }
    CHECK(!"the queue drained");
}

static void startStream(void) {
    wireCount = 0;
    gateClosed = senderAtGate = failSends = terminated = false;
    CHECK(initializeInputStream() == 0);
    CHECK(startInputStream() == 0);
    drain();
    wireCount = 0;
}

static void stopStream(void) {
    stopInputStream();
    destroyInputStream();
}

// Holds the input thread inside a send, with nothing else queued
static void blockSender(void) {
    setGate(true);
    CHECK(sendKey(KEY_FILLER) == 0);
    CHECK(waitForFlag(&senderAtGate));
}

static void fillQueue(void) {
    int i;
    for (i = 0; i < 1000 && sendKey(KEY_FILLER) == 0; i++);
    CHECK(i < 1000);
}

// Copies out the packets with this magic, and returns how many there were
static int recorded(uint32_t magic, WIRE_PACKET* packets, int capacity) {
    int count = 0;
    pthread_mutex_lock(&wireMutex);
    for (int i = 0; i < wireCount; i++) {
        if (wire[i].header.magic == LE32(magic)) {
            if (count < capacity) {
                packets[count] = wire[i];
            }
            count++;
        }
    }
    pthread_mutex_unlock(&wireMutex);
    return count;
}

static void testQueuedUpdatesAreBatched(void) {
    WIRE_PACKET pads[4];

    startStream();
    blockSender();
    CHECK(sendPad(15, 0, 1) == 0);
    CHECK(sendPad(15, 0, 2) == 0);
    CHECK(sendPad(15, 0, 3) == 0);
    CHECK(sendPad(15, A_FLAG | PADDLE1_FLAG, 4) == 0);
    CHECK(sendPad(15, A_FLAG | PADDLE1_FLAG, 5) == 0);
    setGate(false);
    drain();

    CHECK(recorded(MULTI_CONTROLLER_MAGIC, pads, 4) == 2);
    CHECK((short)LE16(pads[0].controller.leftStickX) == 3);
    CHECK(pads[0].controller.buttonFlags == 0);
    CHECK((short)LE16(pads[1].controller.leftStickX) == 5);
    CHECK(pads[1].controller.buttonFlags == LE16(A_FLAG));
    CHECK(pads[1].controller.buttonFlags2 == LE16(PADDLE1_FLAG >> 16));
    for (int i = 0; i < 2; i++) {
        CHECK(pads[i].header.size == BE32(sizeof(NV_MULTI_CONTROLLER_PACKET) - sizeof(uint32_t)));
        CHECK(pads[i].controller.controllerNumber == LE16(15));
        CHECK(pads[i].controller.tailB == LE16(MC_TAIL_B));
    }
    stopStream();
}

static void testControllerRecoversFromFullQueue(void) {
    WIRE_PACKET pads[8];

    startStream();
    blockSender();
    fillQueue();
    // Neither update is queued, so neither may report success
    CHECK(sendPad(0, 0, 100) == LBQ_BOUND_EXCEEDED);
    CHECK(sendPad(0, 0, 200) == LBQ_BOUND_EXCEEDED);
    setGate(false);
    drain();

    wireCount = 0;
    CHECK(sendPad(0, 0, 300) == 0);
    drain();
    CHECK(sendPad(0, 0, 0) == 0);
    drain();
    int count = recorded(MULTI_CONTROLLER_MAGIC, pads, 8);
    CHECK(count == 2);
    CHECK(count >= 1 && (short)LE16(pads[0].controller.leftStickX) == 300);
    CHECK(count >= 2 && (short)LE16(pads[1].controller.leftStickX) == 0);
    stopStream();
}

static void testControllerSurvivesRestart(void) {
    WIRE_PACKET pads[4];

    // A failed send ends the input thread with a controller packet still queued,
    // and teardown frees that packet
    startStream();
    blockSender();
    CHECK(sendPad(3, 0, 100) == 0);
    pthread_mutex_lock(&wireMutex);
    failSends = true;
    pthread_mutex_unlock(&wireMutex);
    setGate(false);
    CHECK(waitForFlag(&terminated));
    stopStream();

    startStream();
    CHECK(sendPad(3, 0, 200) == 0);
    drain();
    int count = recorded(MULTI_CONTROLLER_MAGIC, pads, 4);
    CHECK(count == 1);
    CHECK(count >= 1 && (short)LE16(pads[0].controller.leftStickX) == 200);
    stopStream();
}

static void testControllerNumbersWrap(void) {
    WIRE_PACKET pads[2];

    // 255 is what a caller's -1 becomes
    startStream();
    CHECK(sendPad(16, 0, 100) == 0);
    drain();
    CHECK(sendPad(255, 0, 200) == 0);
    drain();
    CHECK(recorded(MULTI_CONTROLLER_MAGIC, pads, 2) == 2);
    CHECK(pads[0].controller.controllerNumber == LE16(0));
    CHECK(pads[1].controller.controllerNumber == LE16(15));
    stopStream();
}

// Motion on each side of a click must stay on its own side, or a drag starts
// from the wrong place
static void testButtonsEndMouseBatches(void) {
    WIRE_PACKET moves[4];

    startStream();
    blockSender();
    CHECK(LiSendMouseMoveEvent(1, 0) == 0);
    CHECK(LiSendMouseMoveEvent(2, 0) == 0);
    CHECK(LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT) == 0);
    CHECK(LiSendMouseMoveEvent(4, 0) == 0);
    CHECK(LiSendMouseMoveEvent(8, 0) == 0);
    setGate(false);
    drain();

    CHECK(recorded(MOUSE_MOVE_REL_MAGIC, moves, 4) == 2);
    CHECK((short)BE16(moves[0].mouse.deltaX) == 3);
    CHECK((short)BE16(moves[1].mouse.deltaX) == 12);
    CHECK(recorded(MOUSE_BUTTON_DOWN_EVENT_MAGIC, moves, 4) == 1);

    // The filler key that blocked the sender is first
    pthread_mutex_lock(&wireMutex);
    CHECK(wireCount == 4);
    CHECK(wire[1].header.magic == LE32(MOUSE_MOVE_REL_MAGIC));
    CHECK(wire[2].header.magic == LE32(MOUSE_BUTTON_DOWN_EVENT_MAGIC));
    CHECK(wire[3].header.magic == LE32(MOUSE_MOVE_REL_MAGIC));
    pthread_mutex_unlock(&wireMutex);
    stopStream();
}

static void testMotionTypes(void) {
    WIRE_PACKET motion[4];

    startStream();
#ifndef LC_DEBUG
    // Debug builds assert on these
    CHECK(LiSendControllerMotionEvent(0, 0, 1, 2, 3) == -3);
    CHECK(LiSendControllerMotionEvent(0, 3, 1, 2, 3) == -3);
    CHECK(LiSendControllerMotionEvent(0, 255, 1, 2, 3) == -3);
#endif
    CHECK(LiSendControllerMotionEvent(0, LI_MOTION_TYPE_ACCEL, 1, 2, 3) == 0);
    CHECK(LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, 1, 2, 3) == 0);
    drain();
    CHECK(recorded(SS_CONTROLLER_MOTION_MAGIC, motion, 4) == 2);
    stopStream();
}

static void testMotionRecoversFromFullQueue(void) {
    WIRE_PACKET motion[4];
    float x = 4;

    startStream();
    blockSender();
    fillQueue();
    CHECK(LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, 1, 2, 3) == LBQ_BOUND_EXCEEDED);
    CHECK(LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, 1, 2, 3) == LBQ_BOUND_EXCEEDED);
    setGate(false);
    drain();

    CHECK(LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, x, 5, 6) == 0);
    drain();
    CHECK(recorded(SS_CONTROLLER_MOTION_MAGIC, motion, 4) == 1);
    CHECK(memcmp(motion[0].motion.x, &x, sizeof(x)) == 0 || !IS_LITTLE_ENDIAN());
    stopStream();
}

static void* sendMotionUpdates(void* context) {
    for (int i = 0; i < 20000; i++) {
        LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, 1, 2, (float)i);
    }
    return NULL;
}

// Every offer fails here, so one thread clears the pending flag while the other
// checks it. Only -fsanitize=thread can tell whether that's done under the lock.
static void testConcurrentMotionWithFullQueue(void) {
    pthread_t threads[2];
    WIRE_PACKET motion[1];

    startStream();
    blockSender();
    fillQueue();
    for (int i = 0; i < 2; i++) {
        pthread_create(&threads[i], NULL, sendMotionUpdates, NULL);
    }
    for (int i = 0; i < 2; i++) {
        pthread_join(threads[i], NULL);
    }
    setGate(false);
    drain();

    CHECK(LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, 1, 2, 3) == 0);
    drain();
    CHECK(recorded(SS_CONTROLLER_MOTION_MAGIC, motion, 1) == 1);
    stopStream();
}

static void* sendPadUpdates(void* context) {
    for (int i = 0; i < 20000; i++) {
        sendPad(0, (i / 100) % 2 ? A_FLAG : 0, (short)i);
        LiSendControllerMotionEvent(0, LI_MOTION_TYPE_GYRO, (float)i, 0, 0);
    }
    return NULL;
}

static void testConcurrentSenders(void) {
    pthread_t threads[2];
    WIRE_PACKET pads[1];

    startStream();
    for (int i = 0; i < 2; i++) {
        pthread_create(&threads[i], NULL, sendPadUpdates, NULL);
    }
    for (int i = 0; i < 2; i++) {
        pthread_join(threads[i], NULL);
    }
    drain();
    wireCount = 0;
    CHECK(sendPad(0, 0, 1234) == 0);
    drain();
    CHECK(recorded(MULTI_CONTROLLER_MAGIC, pads, 1) == 1);
    CHECK((short)LE16(pads[0].controller.leftStickX) == 1234);
    stopStream();
}

typedef struct {
    LINKED_BLOCKING_QUEUE queue;
    atomic_bool stop;
    atomic_bool outOfRange;
} COUNT_READER;

static void* readItemCount(void* context) {
    COUNT_READER* reader = context;

    while (!atomic_load(&reader->stop)) {
        int count = LbqGetItemCount(&reader->queue);
        if (count < 0 || count > 1) {
            atomic_store(&reader->outOfRange, true);
        }
    }
    return NULL;
}

// The count is read without the queue's lock. -fsanitize=thread checks that it's
// still safe while another thread changes the queue.
static void testItemCountDuringChanges(void) {
    COUNT_READER reader = { 0 };
    LINKED_BLOCKING_QUEUE_ENTRY entry;
    pthread_t thread;
    void* data;

    CHECK(LbqInitializeLinkedBlockingQueue(&reader.queue, 1) == 0);
    pthread_create(&thread, NULL, readItemCount, &reader);
    for (int i = 0; i < 20000; i++) {
        CHECK(LbqOfferQueueItem(&reader.queue, &entry, &entry) == LBQ_SUCCESS);
        CHECK(LbqGetItemCount(&reader.queue) == 1);
        CHECK(LbqPollQueueElement(&reader.queue, &data) == LBQ_SUCCESS);
        CHECK(LbqGetItemCount(&reader.queue) == 0);
    }
    atomic_store(&reader.stop, true);
    pthread_join(thread, NULL);
    CHECK(!atomic_load(&reader.outOfRange));

    LbqSignalQueueShutdown(&reader.queue);
    LbqDestroyLinkedBlockingQueue(&reader.queue);
}

int main(void) {
    static const struct { const char* name; void (*run)(void); } tests[] = {
        { "item count during changes", testItemCountDuringChanges },
        { "queued updates are batched", testQueuedUpdatesAreBatched },
        { "controller recovers from a full queue", testControllerRecoversFromFullQueue },
        { "controller survives a restart", testControllerSurvivesRestart },
        { "controller numbers wrap", testControllerNumbersWrap },
        { "buttons end mouse batches", testButtonsEndMouseBatches },
        { "motion types", testMotionTypes },
        { "motion recovers from a full queue", testMotionRecoversFromFullQueue },
        { "concurrent motion with a full queue", testConcurrentMotionWithFullQueue },
        { "concurrent senders", testConcurrentSenders },
    };
    int failedTests = 0;

    ListenerCallbacks.connectionTerminated = onConnectionTerminated;

    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int before = failures;
        tests[i].run();
        printf("%s: %s\n", failures == before ? "ok" : "FAILED", tests[i].name);
        fflush(stdout);
        failedTests += failures != before;
    }
    return failedTests != 0;
}
