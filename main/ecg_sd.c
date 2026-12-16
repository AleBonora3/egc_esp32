#include "ecg_sd.h"

#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "driver/sdspi_host.h"
#include "esp_crc.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "ecg_detector.h"
#include "ecg_ble.h"

// ECG1, little endian. Gli 8 bit alti dell'indice identificano il tipo.
enum { SAMPLE, BEAT, GAP, END };
typedef struct {
    uint64_t key;
    int64_t value;
} record_t;

typedef struct {
    char magic[4];
    uint32_t sequence;
    int64_t utc_ms;
    uint32_t id;
    uint16_t source, count;
    record_t records[254];
    uint32_t rate, crc;
} block_t;
_Static_assert(sizeof(block_t) == 4096, "ECG1 block size");

static QueueHandle_t records;
static QueueHandle_t closed;
static atomic_bool enabled, busy;
static uint64_t dropped;
static unsigned source_mode;

// Prenotazione prima di START, anche mentre si attende il primo campione.
bool ecg_sd_claim(void)
{
    return !atomic_exchange(&busy, true);
}

void ecg_sd_release(void)
{
    busy = false;
}

// A riposo il primo elemento della coda e' un ID di sessione a 32 bit
// oppure una richiesta BLE. Solo storage_task accede a FatFs.
#define SD_LIST (UINT64_MAX)
#define SD_GET  (UINT64_MAX - 1)

bool ecg_sd_request(bool list, uint32_t file_id)
{
    record_t request = {list ? SD_LIST : SD_GET, file_id};
    return enabled && xQueueSend(records, &request, 0) == pdTRUE;
}

static bool send_file(uint32_t id, bool list, block_t *block)
{
    char path[20];
    snprintf(path, sizeof(path), "/sd/%08" PRIX32 ".BIN", id);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0 ||
        (st.st_size >= sizeof(*block) && read(fd, block, sizeof(*block)) != sizeof(*block))) {
        close(fd);
        return false;
    }
    if (st.st_size < sizeof(*block) || memcmp(block->magic, "ECG1", 4) != 0) {
        close(fd);
        return list;  // Ignora file estranei o privi di un primo blocco completo.
    }
    // Metadati in little endian, contenuti anche nel pacchetto BLE minimo.
    struct __attribute__((packed)) {
        uint32_t file_id, size;
        int64_t utc_ms;
        uint16_t source;
    } info = {id, st.st_size, block->utc_ms, block->source};
    bool ok = ecg_ble_send('F', &info, sizeof(info));
    for (uint32_t i = 0; !list && ok && i < info.size / sizeof(*block); ++i) {
        ok = (i == 0 || read(fd, block, sizeof(*block)) == sizeof(*block)) &&
             ecg_ble_send('D', block, sizeof(*block));
    }
    return close(fd) == 0 && ok && (list || info.size % sizeof(*block) == 0);
}

static bool list_files(block_t *block)
{
    DIR *dir = opendir("/sd");
    if (!dir) {
        return false;
    }
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            ok = errno == 0;
            break;
        }
        const char *name = entry->d_name;
        if (strspn(name, "0123456789ABCDEFabcdef") == 8 && strcasecmp(name + 8, ".BIN") == 0) {
            ok = send_file(strtoul(name, NULL, 16), true, block);
        }
    }
    return closedir(dir) == 0 && ok;
}

static int open_file(uint32_t id, char path[20])
{
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        snprintf(path, 20, "/sd/%08" PRIX32 ".BIN", id + attempt);
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            printf("# SD FILE %s\n", path + 4);
            return fd;
        }
        if (errno != EEXIST) {
            break;
        }
    }
    printf("# SD ERROR apertura errno=%d\n", errno);
    return -1;
}

static void storage_task(void *arg)
{
    const spi_bus_config_t bus = {
        .mosi_io_num = 6, .miso_io_num = 8, .sclk_io_num = 7,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096,
    };
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    host.max_freq_khz = 10000;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = host.slot;
    slot.gpio_cs = GPIO_NUM_5;
    const esp_vfs_fat_mount_config_t config = {.max_files = 1, .format_if_mount_failed = false};
    esp_err_t bus_err = spi_bus_initialize(host.slot, &bus, SPI_DMA_CH_AUTO);

    static block_t block;
    for (;;) {
        record_t item;
        xQueueReceive(records, &item, portMAX_DELAY);
        memset(&block, 0, sizeof(block));
        memcpy(block.magic, "ECG1", 4);
        block.utc_ms = item.value;
        block.id = (uint32_t)item.key;
        block.source = source_mode;
        block.rate = ECG_SAMPLE_RATE;
        sdmmc_card_t *card = NULL;
        esp_err_t err = bus_err;
        if (err == ESP_OK) {
            err = esp_vfs_fat_sdspi_mount("/sd", &host, &slot, &config, &card);
        }
        if (err != ESP_OK) {
            printf("# SD ERROR montaggio %s\n", esp_err_to_name(err));
        }
        if (item.key == SD_LIST || item.key == SD_GET) {
            bool success = card && (item.key == SD_LIST ? list_files(&block)
                                                        : send_file(item.value, false, &block));
            if (card && esp_vfs_fat_sdcard_unmount("/sd", card) != ESP_OK) {
                success = false;
            }
            ecg_ble_send(success ? 'Z' : 'E', NULL, 0);
            ecg_sd_release();
            continue;
        }
        char path[20];
        int fd = card ? open_file(block.id, path) : -1;
        bool ok = fd >= 0;
        bool last;
        do {
            // Anche dopo un errore, consuma fino a END per separare le sessioni.
            xQueueReceive(records, &item, portMAX_DELAY);
            last = (item.key >> 56) == END;
            if (!ok) {
                continue;
            }
            block.records[block.count++] = item;
            if (last || block.count == 254) {
                block.crc = esp_crc32_le(0, (const uint8_t *)&block, sizeof(block) - 4);
                if (write(fd, &block, sizeof(block)) != sizeof(block) || fsync(fd) != 0) {
                    puts("# SD ERROR scrittura o spazio esaurito");
                    ok = false;
                }
                ++block.sequence;
                block.count = 0;
                memset(block.records, 0, sizeof(block.records));
            }
        } while (!last);
        if (fd >= 0 && close(fd) != 0) {
            puts("# SD ERROR chiusura");
            ok = false;
        }
        uint32_t written = block.sequence;
#ifdef CONFIG_ECG_SYNTHETIC_SOURCE
        // Solo per prove brevi: rileggi il file chiuso riutilizzando il buffer da 4 KiB.
        if (ok && written <= 32) {
            uint32_t id = block.id;
            fd = open(path, O_RDONLY);
            ok = fd >= 0;
            for (uint32_t i = 0; ok && i < written; ++i) {
                ok = read(fd, &block, sizeof(block)) == sizeof(block) &&
                     block.sequence == i && block.id == id &&
                     block.crc == esp_crc32_le(0, (const uint8_t *)&block, sizeof(block) - 4);
            }
            if (fd >= 0) {
                ok = read(fd, &block, 1) == 0 && ok;
                ok = close(fd) == 0 && ok;
            }
            puts(ok ? "# SD READBACK CRC OK" : "# SD ERROR rilettura o CRC");
        }
#endif
        if (card && esp_vfs_fat_sdcard_unmount("/sd", card) != ESP_OK) {
            puts("# SD ERROR smontaggio");
            ok = false;
        }
        if (!ok) {
            written = 0;
        }
        xQueueSend(closed, &written, 0);
    }
}

void ecg_sd_init(unsigned source)
{
    source_mode = source;
    records = xQueueCreate(512, sizeof(record_t));
    closed = xQueueCreate(1, sizeof(uint32_t));
    enabled = records && closed && xTaskCreate(storage_task, "ecg_sd", 6144, NULL,
                                              tskIDLE_PRIORITY + 1, NULL) == pdPASS;
}

void ecg_sd_start(uint32_t id, int64_t utc_ms)
{
    dropped = 0;
    if (enabled) {
        record_t start = {id, utc_ms};
        xQueueSend(records, &start, 0);
    }
}

static void enqueue(unsigned kind, uint64_t index, int64_t value)
{
    if (enabled) {
        // Un solo produttore. Riserva sempre un posto per END.
        record_t item = {((uint64_t)kind << 56) | index, value};
        if (uxQueueSpacesAvailable(records) <= 1 || xQueueSend(records, &item, 0) != pdTRUE) {
            ++dropped;
        }
    }
}

void ecg_sd_frame(const ecg_frame_t *frame)
{
    if (frame->kind == ECG_FRAME_SAMPLE) {
        enqueue(SAMPLE, frame->index, frame->counts);
    } else {
        enqueue(BEAT, frame->index, frame->rr_us);
    }
}

void ecg_sd_gap(uint64_t index, uint32_t unknown)
{
    enqueue(GAP, index, unknown);
}

// Dopo il risultato non arrivano altri frame fino al prossimo START.
void ecg_sd_finish(const ecg_result_t *result)
{
    if (!result->samples) {
        return;
    }
    if (!enabled) {
        puts("# SD ERROR archivio disabilitato");
        return;
    }
    record_t end = {((uint64_t)END << 56) | (dropped << 8) | result->status, result->elapsed_us};
    xQueueSend(records, &end, 0);
    if (dropped) {
        printf("# SD ERROR coda piena scartati=%" PRIu64 "\n", dropped);
    }
    uint32_t written;
    if (xQueueReceive(closed, &written, pdMS_TO_TICKS(3000)) != pdTRUE) {
        puts("# SD ERROR timeout chiusura, riavviare prima di riutilizzare la SD");
        enabled = false;
    } else if (written && !dropped) {
        printf("# SD OK blocchi=%" PRIu32 "\n", written);
    }
}
