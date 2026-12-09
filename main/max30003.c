#include "max30003.h"

#include <inttypes.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"

#define MAX30003_INT_GPIO   GPIO_NUM_4
#define MAX30003_CS_GPIO   10
#define MAX30003_MOSI_GPIO 11
#define MAX30003_SCK_GPIO  12
#define MAX30003_MISO_GPIO 13

#define MAX30003_REG_NOOP      0x00
#define MAX30003_REG_STATUS    0x01
#define MAX30003_REG_EN_INT    0x02
#define MAX30003_REG_MNGR_INT  0x04
#define MAX30003_REG_SW_RST    0x08
#define MAX30003_REG_SYNCH     0x09
#define MAX30003_REG_FIFO_RST  0x0A
#define MAX30003_REG_INFO      0x0F
#define MAX30003_REG_CNFG_GEN  0x10
#define MAX30003_REG_CNFG_CAL  0x12
#define MAX30003_REG_CNFG_EMUX 0x14
#define MAX30003_REG_CNFG_ECG  0x15
#define MAX30003_REG_ECG_FIFO  0x21

#define MAX30003_INFO_MASK  0xF03000u
#define MAX30003_INFO_MATCH 0x503000u
#define MAX30003_STATUS_PLLINT (1u << 8)
#define MAX30003_STATUS_EOVF   (1u << 22)
#define MAX30003_STATUS_EINT   (1u << 23)
#define MAX30003_FIFO_WATERMARK 8u
#define MAX30003_INTB_CMOS 1u

#define MAX30003_ETAG_VALID     0u
#define MAX30003_ETAG_VALID_EOF 2u
#define MAX30003_ETAG_FAST_EOF  3u
#define MAX30003_ETAG_EMPTY     6u
#define MAX30003_ETAG_OVERFLOW  7u

static spi_device_handle_t sensor;

static uint32_t max30003_read_register(spi_device_handle_t sensor, uint8_t address)
{
    spi_transaction_t transaction = {
        .flags = SPI_TRANS_USE_RXDATA,
        .cmd = (address << 1) | 1,  // Indirizzo sui primi 7 bit, lettura sull'ultimo.
        .rxlength = 24,
    };

    ESP_ERROR_CHECK(spi_device_polling_transmit(sensor, &transaction));

    // Il MAX30003 invia prima il byte piu significativo.
    return ((uint32_t)transaction.rx_data[0] << 16)
         | ((uint32_t)transaction.rx_data[1] << 8)
         | transaction.rx_data[2];
}

static void max30003_write_register(spi_device_handle_t sensor, uint8_t address, uint32_t value)
{
    spi_transaction_t transaction = {
        .flags = SPI_TRANS_USE_TXDATA,
        .cmd = address << 1,  // Bit 0 a zero per una scrittura.
        .length = 24,
        .tx_data = {(uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value},
    };

    ESP_ERROR_CHECK(spi_device_polling_transmit(sensor, &transaction));
}

static bool max30003_configure(spi_device_handle_t sensor, bool internal_calibration)
{
    const struct {
        uint8_t address;
        const char *name;
        uint32_t value;
        uint32_t mask;
    } settings[] = {
        // Datasheet Rev. 3, tabelle 24, 26, 29 e 21.
        // Calibrazione interna bipolare a 1 Hz oppure generatore interno spento.
        {MAX30003_REG_CNFG_CAL, "CNFG_CAL", internal_calibration ? 0x604800u : 0x000000u, 0x707FFFu},
        // Seleziona VCALP/VCALN oppure chiude gli switch degli ingressi del jack.
        {MAX30003_REG_CNFG_EMUX, "CNFG_EMUX", internal_calibration ? 0x3B0000u : 0x000000u, 0xBF0000u},
        {MAX30003_REG_CNFG_ECG,  "CNFG_ECG",  0x405000u, 0xC37000u},  // 256 SPS, gain 20, HPF 0.5 Hz, LPF 40.96 Hz.
        // EFIT e il numero di campioni richiesti meno uno. Bit 2 al valore di reset.
        {MAX30003_REG_MNGR_INT, "MNGR_INT", ((MAX30003_FIFO_WATERMARK - 1u) << 19) | (1u << 2), 0xF80077u},
        {MAX30003_REG_EN_INT, "EN_INT", MAX30003_STATUS_EINT | MAX30003_STATUS_EOVF | MAX30003_INTB_CMOS, 0xF00F03u},
        // EN_ECG e FMSTR comuni. Il simulatore usa il bias a VMID da 100 MOhm su entrambi gli ingressi.
        {MAX30003_REG_CNFG_GEN, "CNFG_GEN", internal_calibration ? 0x080004u : 0x080017u, 0xF83FFFu},
    };

    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i) {
        max30003_write_register(sensor, settings[i].address, settings[i].value);
        uint32_t readback = max30003_read_register(sensor, settings[i].address);
        if ((readback & settings[i].mask) != (settings[i].value & settings[i].mask)) {
            printf("# %s: scritto 0x%06" PRIX32 ", letto 0x%06" PRIX32 "\n",
                   settings[i].name, settings[i].value, readback);
            return false;
        }
        ESP_LOGD("MAX30003", "%s = 0x%06" PRIX32 " | OK", settings[i].name, readback);
    }

    // PLLINT resta latched fino alla lettura di STATUS anche dopo il lock.
    unsigned clear_reads = 0;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(10));
        uint32_t status = max30003_read_register(sensor, MAX30003_REG_STATUS);
        clear_reads = (status & MAX30003_STATUS_PLLINT) ? 0 : clear_reads + 1;
        if (clear_reads == 2) {
            return true;
        }
    }

    printf("# Timeout PLL: controlla il clock FCLK del MAX30003\n");
    return false;
}

static void max30003_fifo_isr(void *arg)
{
    BaseType_t task_woken = pdFALSE;
    vTaskNotifyGiveFromISR((TaskHandle_t)arg, &task_woken);
    if (task_woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

esp_err_t max30003_start(bool internal_calibration, TaskHandle_t owner)
{
    const spi_bus_config_t bus_config = {
        .mosi_io_num = MAX30003_MOSI_GPIO,
        .miso_io_num = MAX30003_MISO_GPIO,
        .sclk_io_num = MAX30003_SCK_GPIO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus_config, SPI_DMA_DISABLED));

    const spi_device_interface_config_t sensor_config = {
        .command_bits = 8,
        .mode = 0,
        .clock_speed_hz = 1000000,
        .spics_io_num = MAX30003_CS_GPIO,
        .cs_ena_pretrans = 1,
        .cs_ena_posttrans = 1,
        .queue_size = 1,
        .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_NO_DUMMY,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &sensor_config, &sensor));

    vTaskDelay(pdMS_TO_TICKS(100));
    max30003_write_register(sensor, MAX30003_REG_SW_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    // Datasheet p. 32: premetti un NO-OP alla lettura di INFO dopo il reset.
    (void)max30003_read_register(sensor, MAX30003_REG_NOOP);

    uint32_t info = max30003_read_register(sensor, MAX30003_REG_INFO);
    if ((info & MAX30003_INFO_MASK) != MAX30003_INFO_MATCH) {
        printf("# INFO = 0x%06" PRIX32 " | firma inattesa\n", info);
        return ESP_FAIL;
    }
    printf("# INFO = 0x%06" PRIX32 " | MAX30003 riconosciuto\n", info);

    if (!max30003_configure(sensor, internal_calibration)) {
        return ESP_FAIL;
    }

    const gpio_config_t irq_config = {
        .pin_bit_mask = 1ULL << MAX30003_INT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&irq_config));
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(MAX30003_INT_GPIO, max30003_fifo_isr, owner));

    max30003_write_register(sensor, MAX30003_REG_SYNCH, 0);
    return ESP_OK;
}

void max30003_read_batch(uint64_t *next_sample, max30003_batch_t *batch)
{
    batch->count = 0;
    unsigned tag = MAX30003_ETAG_EMPTY;
    for (unsigned i = 0; i < MAX30003_FIFO_DEPTH; ++i) {
        uint32_t word = max30003_read_register(sensor, MAX30003_REG_ECG_FIFO);
        tag = (word >> 3) & 7u;
        if (tag > MAX30003_ETAG_FAST_EOF) {
            break;
        }

        // Un campione FAST occupa comunque una posizione temporale.
        uint64_t index = (*next_sample)++;
        if (tag == MAX30003_ETAG_VALID || tag == MAX30003_ETAG_VALID_EOF) {
            uint32_t raw18 = word >> 6;
            int32_t counts = (int32_t)(raw18 & 0x1FFFFu) - (int32_t)(raw18 & 0x20000u);
            batch->samples[batch->count++] = (max30003_sample_t){.index = index, .counts = counts};
        }
        if (tag >= MAX30003_ETAG_VALID_EOF) {
            break;
        }
    }

    if (max30003_read_register(sensor, MAX30003_REG_STATUS) & MAX30003_STATUS_EOVF) {
        tag = MAX30003_ETAG_OVERFLOW;
    }
    batch->overflow = tag == MAX30003_ETAG_OVERFLOW;
    batch->reserved_tag = tag > MAX30003_ETAG_FAST_EOF && tag < MAX30003_ETAG_EMPTY;
    if (batch->overflow || batch->reserved_tag) {
        max30003_write_register(sensor, MAX30003_REG_FIFO_RST, 0);
        // Riserva una posizione per indicare il buco anche nel CSV a tre colonne.
        // La lunghezza effettiva del tratto mancante resta ignota.
        ++*next_sample;
        batch->count = 0;
    }
}
