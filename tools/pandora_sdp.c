// pandora_sdp.c - publish an SDP record for the Pandora app UUID and accept the
// RFCOMM connection the head unit opens.
//
// Why: the radio's AppLink (MgrBt_ServiceList) enumerates the app UUIDs from
// ClientAppInfo.bin over SDP. A successful service connect for the Pandora UUID
// ends up in MgrBt_ServiceConnectResult -> CModeManager::OnAppConnected ->
// CAppDB::SetAppConnected(idx, 1, TRUE), which is exactly the flag that makes the
// Pandora tile launch AppPdr.exe instead of showing "connecting...".
//
// Build:  gcc -O2 -o pandora_sdp pandora_sdp.c -lbluetooth
// Run:    ./pandora_sdp [channel]        (default channel 7)
//
// The record is not persistent: re-run this after bluetoothd restarts.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/socket.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/hci.h>
#include <bluetooth/hci_lib.h>
#include <bluetooth/sdp.h>
#include <bluetooth/sdp_lib.h>
#include <bluetooth/rfcomm.h>

// 453994d5-d58b-96f9-6616-b37f586ba2ec, in SDP wire (big-endian) order.
static const uint8_t PANDORA_UUID[16] = {
    0x45, 0x39, 0x94, 0xd5, 0xd5, 0x8b, 0x96, 0xf9,
    0x66, 0x16, 0xb3, 0x7f, 0x58, 0x6b, 0xa2, 0xec
};

static volatile int running = 1;

static void on_signal(int sig)
{
    (void)sig;
    running = 0;
}

static void hexdump(const char *tag, const unsigned char *p, int n)
{
    printf("%s %d:", tag, n);
    for (int i = 0; i < n; i++)
        printf(" %02x", p[i]);
    printf("\n");
    fflush(stdout);
}

// Some kernels refuse sdp_connect() with a wildcard source address (ENOENT);
// binding to the adapter's own address works. Try both.
static sdp_session_t *open_sdp(void)
{
    sdp_session_t *s;
    int dev;
    bdaddr_t ba;

    s = sdp_connect(BDADDR_ANY, BDADDR_LOCAL, SDP_RETRY_IF_BUSY);
    if (s)
        return s;
    fprintf(stderr, "sdp_connect(any): %s\n", strerror(errno));

    dev = hci_get_route(NULL);
    if (dev < 0) {
        fprintf(stderr, "hci_get_route: no adapter (%s)\n", strerror(errno));
        return NULL;
    }
    if (hci_devba(dev, &ba) < 0) {
        fprintf(stderr, "hci_devba: %s\n", strerror(errno));
        hci_close_dev(dev);
        return NULL;
    }
    hci_close_dev(dev);

    s = sdp_connect(&ba, BDADDR_LOCAL, SDP_RETRY_IF_BUSY);
    if (!s)
        fprintf(stderr, "sdp_connect(adapter): %s\n", strerror(errno));
    return s;
}

static int register_record(int channel)
{
    sdp_session_t *sess;
    sdp_record_t *rec;
    uuid_t svc_uuid, root_uuid, l2cap_uuid, rfcomm_uuid;
    uint128_t pandora;
    uint8_t chan = (uint8_t)channel;
    sdp_list_t *svclass, *root, *l2cap, *rfcomm, *ap;
    sdp_data_t *chan_data;

    memcpy(&pandora, PANDORA_UUID, sizeof(pandora));
    sdp_uuid128_create(&svc_uuid, &pandora);
    sdp_uuid16_create(&root_uuid, PUBLIC_BROWSE_GROUP);
    sdp_uuid16_create(&l2cap_uuid, L2CAP_UUID);
    sdp_uuid16_create(&rfcomm_uuid, RFCOMM_UUID);

    sess = open_sdp();
    if (!sess) {
        fprintf(stderr, "cannot reach the local SDP server; is bluetoothd running?\n");
        return -1;
    }

    rec = sdp_record_alloc();
    if (!rec) {
        fprintf(stderr, "sdp_record_alloc failed\n");
        sdp_close(sess);
        return -1;
    }

    svclass = sdp_list_append(NULL, &svc_uuid);
    sdp_set_service_classes(rec, svclass);

    root = sdp_list_append(NULL, &root_uuid);
    sdp_set_browse_groups(rec, root);

    l2cap = sdp_list_append(NULL, &l2cap_uuid);
    rfcomm = sdp_list_append(NULL, &rfcomm_uuid);
    chan_data = sdp_data_alloc(SDP_UINT8, &chan);
    sdp_list_append(rfcomm, chan_data);

    // A list of protocol descriptor lists: [L2CAP] then [RFCOMM, channel].
    ap = sdp_list_append(NULL, l2cap);
    sdp_list_append(ap, rfcomm);
    sdp_set_access_protos(rec, ap);

    sdp_set_info_attr(rec, "Pandora", "Pandora Link", NULL);

    if (sdp_record_register(sess, rec, 0) < 0) {
        perror("sdp_record_register");
        sdp_record_free(rec);
        sdp_close(sess);
        return -1;
    }

    printf("registered Pandora SDP record on RFCOMM channel %d (handle 0x%x)\n",
           channel, rec->handle);
    fflush(stdout);

    sdp_record_free(rec);
    sdp_close(sess);
    return 0;
}

static int listen_rfcomm(int channel)
{
    struct sockaddr_rc addr;
    int s, fd;

    s = socket(AF_BLUETOOTH, SOCK_STREAM, BTPROTO_RFCOMM);
    if (s < 0) {
        perror("socket(AF_BLUETOOTH)");
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.rc_family = AF_BLUETOOTH;
    bacpy(&addr.rc_bdaddr, BDADDR_ANY);
    addr.rc_channel = (uint8_t)channel;

    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind(RFCOMM)");
        close(s);
        return -1;
    }
    if (listen(s, 4) < 0) {
        perror("listen");
        close(s);
        return -1;
    }

    printf("listening on RFCOMM channel %d\n", channel);
    fflush(stdout);

    while (running) {
        struct sockaddr_rc peer;
        socklen_t plen = sizeof(peer);
        char ba[18];

        fd = accept(s, (struct sockaddr *)&peer, &plen);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            break;
        }

        ba2str(&peer.rc_bdaddr, ba);
        printf("connection from %s (channel %d)\n", ba, peer.rc_channel);
        fflush(stdout);

        // Keep it open and log whatever the radio sends. No protocol is needed:
        // the connect event itself is what flips the app-connected flag.
        for (;;) {
            unsigned char buf[512];
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n <= 0)
                break;
            hexdump("rx", buf, (int)n);
        }

        printf("connection closed\n");
        fflush(stdout);
        close(fd);
    }

    close(s);
    return 0;
}

int main(int argc, char **argv)
{
    int channel = (argc > 1) ? atoi(argv[1]) : 7;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (register_record(channel) < 0)
        return 1;

    return listen_rfcomm(channel) < 0 ? 1 : 0;
}
