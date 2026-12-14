#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define WMT_DETECT_IOC_MAGIC          'w'
#define COMBO_IOCTL_GET_CHIP_ID       _IOR(WMT_DETECT_IOC_MAGIC, 0, int)
#define COMBO_IOCTL_SET_CHIP_ID       _IOW(WMT_DETECT_IOC_MAGIC, 1, int)
#define COMBO_IOCTL_GET_SOC_CHIP_ID   _IOR(WMT_DETECT_IOC_MAGIC, 3, int)
#define COMBO_IOCTL_DO_MODULE_INIT    _IOR(WMT_DETECT_IOC_MAGIC, 4, int)

#define WMT_IOC_MAGIC                 0xa0
#define WMT_IOCTL_SET_PATCH_NAME      _IOW(WMT_IOC_MAGIC, 4, char *)
#define WMT_IOCTL_SET_STP_MODE        _IOW(WMT_IOC_MAGIC, 5, int)
#define WMT_IOCTL_SET_PATCH_NUM       _IOW(WMT_IOC_MAGIC, 14, int)
#define WMT_IOCTL_SET_PATCH_INFO      _IOW(WMT_IOC_MAGIC, 15, char *)
#define WMT_IOCTL_WMT_CFG_NAME        _IOWR(WMT_IOC_MAGIC, 21, char *)
#define WMT_IOCTL_WMT_QUERY_CHIPID    _IOR(WMT_IOC_MAGIC, 22, int)
#define WMT_IOCTL_WMT_TELL_CHIPID     _IOW(WMT_IOC_MAGIC, 23, int)
#define WMT_IOCTL_SET_ROM_PATCH_INFO  _IOW(WMT_IOC_MAGIC, 31, char *)

#define WMTDRV_TYPE_BT    0
#define WMTDRV_TYPE_WIFI  3
#define WMTDRV_TYPE_WMT   4

struct wmt_rom_patch_info {
    uint32_t type;
    uint8_t addRess[4];
    uint8_t patchName[256];
};

struct wmt_patch_info {
    uint32_t dowloadSeq;
    uint8_t addRess[4];
    uint8_t patchName[256];
};

static int g_stpwmt_fd = -1;
static volatile int g_stop = 0;

static int wait_dev(const char *path, int timeout_ms)
{
    for (int i = 0; i < timeout_ms / 100; i++) {
        int fd = open(path, O_RDWR);
        if (fd >= 0) return fd;
        usleep(100000);
    }
    return -1;
}

static void set_rom_patch(int fd, uint32_t type, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3, const char *name)
{
    struct wmt_rom_patch_info info;
    memset(&info, 0, sizeof(info));
    info.type = type;
    info.addRess[0] = b0;
    info.addRess[1] = b1;
    info.addRess[2] = b2;
    info.addRess[3] = b3;
    snprintf((char *)info.patchName, sizeof(info.patchName), "%s", name);
    int ret = ioctl(fd, WMT_IOCTL_SET_ROM_PATCH_INFO, &info);
    printf("[silex-wmt] SET_ROM_PATCH_INFO(type=%u, %s) -> %d\n", type, name, ret);
}

static void *wmt_upcall_thread(void *arg)
{
    (void)arg;
    char buf[256];
    while (!g_stop) {
        memset(buf, 0, sizeof(buf));
        ssize_t n = read(g_stpwmt_fd, buf, sizeof(buf) - 1);
        if (n <= 0) {
            usleep(50000);
            continue;
        }
        buf[n] = '\0';
        printf("[silex-wmt-upcall] kernel asked: '%s'\n", buf);
        fflush(stdout);

        if (strncmp(buf, "srh_patch", 9) == 0) {
            int r1 = ioctl(g_stpwmt_fd, WMT_IOCTL_SET_PATCH_NUM, 1);
            struct wmt_patch_info pi;
            memset(&pi, 0, sizeof(pi));
            pi.dowloadSeq = 1;
            /* From soc1_0_patch_mcu_1_1_hdr.bin bytes 24..27: 11 c0 01 00
             * byte 24 (0x11) is total/seq (1/1); PDA load address is 0x0001c000 (LSB: 00 c0 01 00) */
            pi.addRess[0] = 0x00;
            pi.addRess[1] = 0xc0;
            pi.addRess[2] = 0x01;
            pi.addRess[3] = 0x00;
            snprintf((char *)pi.patchName, sizeof(pi.patchName), "soc1_0_patch_mcu_1_1_hdr.bin");
            int r2 = ioctl(g_stpwmt_fd, WMT_IOCTL_SET_PATCH_INFO, &pi);
            printf("[silex-wmt-upcall] SET_PATCH_NUM(1)->%d SET_PATCH_INFO->%d\n", r1, r2);
            ssize_t w = write(g_stpwmt_fd, "ok", 2);
            printf("[silex-wmt-upcall] replied 'ok' (%zd)\n", w);
        } else {
            ssize_t w = write(g_stpwmt_fd, "ok", 2);
            printf("[silex-wmt-upcall] replied 'ok' to '%s' (%zd)\n", buf, w);
        }
        fflush(stdout);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int fd, ret, chip_id = 0x6765;
    int detect_only = (argc > 1 && strcmp(argv[1], "--detect-only") == 0);
    int wifi_only = (argc > 1 && strcmp(argv[1], "--wifi-on") == 0);

    if (!wifi_only) {
        printf("[silex-wmt] Step 1: /dev/wmtdetect\n");
        fd = wait_dev("/dev/wmtdetect", 5000);
        if (fd < 0) {
            fprintf(stderr, "[silex-wmt] ERROR: failed to open /dev/wmtdetect: %s\n", strerror(errno));
            return 1;
        }
        ret = ioctl(fd, COMBO_IOCTL_GET_SOC_CHIP_ID, 0);
        printf("[silex-wmt] GET_SOC_CHIP_ID -> 0x%x\n", ret);
        if (ret > 0) chip_id = ret;

        ret = ioctl(fd, COMBO_IOCTL_SET_CHIP_ID, chip_id);
        printf("[silex-wmt] SET_CHIP_ID(0x%x) -> %d\n", chip_id, ret);

        ret = ioctl(fd, COMBO_IOCTL_DO_MODULE_INIT, chip_id);
        printf("[silex-wmt] DO_MODULE_INIT(0x%x) -> %d\n", chip_id, ret);
        close(fd);
        if (detect_only)
            return 0;
    }

    printf("[silex-wmt] Step 2: /dev/stpwmt\n");
    g_stpwmt_fd = wait_dev("/dev/stpwmt", 5000);
    if (g_stpwmt_fd < 0) {
        fprintf(stderr, "[silex-wmt] ERROR: failed to open /dev/stpwmt: %s\n", strerror(errno));
        return 1;
    }

    ret = ioctl(g_stpwmt_fd, WMT_IOCTL_WMT_TELL_CHIPID, chip_id);
    printf("[silex-wmt] TELL_CHIPID(0x%x) -> %d\n", chip_id, ret);

    char cfg_name[256] = "WMT_SOC.cfg";
    ret = ioctl(g_stpwmt_fd, WMT_IOCTL_WMT_CFG_NAME, cfg_name);
    printf("[silex-wmt] WMT_CFG_NAME(%s) -> %d\n", cfg_name, ret);

    char patch_name[256] = "soc1_0_patch_mcu_1_1_hdr.bin";
    ret = ioctl(g_stpwmt_fd, WMT_IOCTL_SET_PATCH_NAME, patch_name);
    printf("[silex-wmt] SET_PATCH_NAME(%s) -> %d\n", patch_name, ret);

    ret = ioctl(g_stpwmt_fd, WMT_IOCTL_SET_PATCH_NUM, 1);
    {
        struct wmt_patch_info pi;
        memset(&pi, 0, sizeof(pi));
        pi.dowloadSeq = 1;
        pi.addRess[0] = 0x00;
        pi.addRess[1] = 0xc0;
        pi.addRess[2] = 0x01;
        pi.addRess[3] = 0x00;
        snprintf((char *)pi.patchName, sizeof(pi.patchName), "soc1_0_patch_mcu_1_1_hdr.bin");
        int r2 = ioctl(g_stpwmt_fd, WMT_IOCTL_SET_PATCH_INFO, &pi);
        printf("[silex-wmt] PRE SET_PATCH_NUM(1)->%d SET_PATCH_INFO(0x0001c000)->%d\n", ret, r2);
    }

    set_rom_patch(g_stpwmt_fd, WMTDRV_TYPE_WMT,  0x00, 0x00, 0x00, 0x00, "soc1_0_ram_mcu_1_1_hdr.bin");
    set_rom_patch(g_stpwmt_fd, WMTDRV_TYPE_BT,   0x00, 0x00, 0x08, 0x00, "soc1_0_ram_bt_1_1_hdr.bin");
    set_rom_patch(g_stpwmt_fd, WMTDRV_TYPE_WIFI, 0x00, 0x00, 0x14, 0x00, "soc1_0_ram_wifi_1_1_hdr.bin");

    ret = ioctl(g_stpwmt_fd, WMT_IOCTL_SET_STP_MODE, 0x23);
    printf("[silex-wmt] SET_STP_MODE(0x23=BTIF_FULL|FM_COMM) -> %d\n", ret);

    ret = ioctl(g_stpwmt_fd, WMT_IOCTL_WMT_QUERY_CHIPID, 0);
    printf("[silex-wmt] QUERY_CHIPID -> 0x%x\n", ret);

    pthread_t th;
    pthread_create(&th, NULL, wmt_upcall_thread, NULL);
    usleep(100000);

    printf("[silex-wmt] Step 3: Power ON Wi-Fi via /dev/wmtWifi\n");
    fflush(stdout);
    fd = wait_dev("/dev/wmtWifi", 5000);
    if (fd < 0) {
        fprintf(stderr, "[silex-wmt] ERROR: failed to open /dev/wmtWifi: %s\n", strerror(errno));
        return 2;
    }
    ssize_t n = write(fd, "1", 1);
    printf("[silex-wmt] write('1') to /dev/wmtWifi -> %zd (errno=%d %s)\n",
           n, errno, n < 0 ? strerror(errno) : "ok");
    close(fd);

    g_stop = 1;
    close(g_stpwmt_fd);
    return (n == 1) ? 0 : 3;
}
