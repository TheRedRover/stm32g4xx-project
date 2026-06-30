#include "bmp280.h"

#define BMP280_TIMEOUT    10U
#define BMP280_REG_ID     0xD0U
#define BMP280_REG_CALIB  0x88U
#define BMP280_REG_CONFIG 0xF5U
#define BMP280_REG_CTRL   0xF4U
#define BMP280_REG_DATA   0xF7U

static int reg_write(bmp280_t *dev, I2C_HandleTypeDef *hi2c, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    return (HAL_I2C_Master_Transmit(hi2c, dev->addr, buf, 2U, BMP280_TIMEOUT) == HAL_OK)
               ? 0
               : -1;
}

static int reg_read(bmp280_t *dev, I2C_HandleTypeDef *hi2c, uint8_t reg, uint8_t *out, uint16_t len)
{
    if (HAL_I2C_Master_Transmit(hi2c, dev->addr, &reg, 1U, BMP280_TIMEOUT) != HAL_OK)
    {
        return -1;
    }
    return (HAL_I2C_Master_Receive(hi2c, dev->addr, out, len, BMP280_TIMEOUT) == HAL_OK)
               ? 0
               : -1;
}

int BMP280_Init(bmp280_t *dev, I2C_HandleTypeDef *hi2c, uint8_t addr_7bit)
{
    dev->addr = (uint8_t)(addr_7bit << 1);

    /* Verify chip ID: BMP280 = 0x56/0x57/0x58, BME280 = 0x60 */
    uint8_t id;
    if (reg_read(dev, hi2c, BMP280_REG_ID, &id, 1U) != 0 ||
        (id != 0x56U && id != 0x57U && id != 0x58U && id != 0x60U))
    {
        return -1;
    }

    /* Read 24 calibration bytes (0x88-0x9F) */
    uint8_t cal[24];
    if (reg_read(dev, hi2c, BMP280_REG_CALIB, cal, sizeof(cal)) != 0)
    {
        return -1;
    }

    dev->dig_T1 = (uint16_t)(cal[0]  | ((uint16_t)cal[1]  << 8));
    dev->dig_T2 = (int16_t) (cal[2]  | ((uint16_t)cal[3]  << 8));
    dev->dig_T3 = (int16_t) (cal[4]  | ((uint16_t)cal[5]  << 8));
    dev->dig_P1 = (uint16_t)(cal[6]  | ((uint16_t)cal[7]  << 8));
    dev->dig_P2 = (int16_t) (cal[8]  | ((uint16_t)cal[9]  << 8));
    dev->dig_P3 = (int16_t) (cal[10] | ((uint16_t)cal[11] << 8));
    dev->dig_P4 = (int16_t) (cal[12] | ((uint16_t)cal[13] << 8));
    dev->dig_P5 = (int16_t) (cal[14] | ((uint16_t)cal[15] << 8));
    dev->dig_P6 = (int16_t) (cal[16] | ((uint16_t)cal[17] << 8));
    dev->dig_P7 = (int16_t) (cal[18] | ((uint16_t)cal[19] << 8));
    dev->dig_P8 = (int16_t) (cal[20] | ((uint16_t)cal[21] << 8));
    dev->dig_P9 = (int16_t) (cal[22] | ((uint16_t)cal[23] << 8));

    /* config: t_sb=000 (0.5 ms standby), filter=100 (coeff 16) */
    if (reg_write(dev, hi2c, BMP280_REG_CONFIG, 0x10U) != 0)
    {
        return -1;
    }

    /* ctrl_meas: osrs_t=010 (×2), osrs_p=101 (×16), mode=11 (normal) */
    if (reg_write(dev, hi2c, BMP280_REG_CTRL, 0x57U) != 0)
    {
        return -1;
    }

    return 0;
}

int BMP280_Read(bmp280_t *dev, I2C_HandleTypeDef *hi2c, uint32_t *pressure_pa)
{
    uint8_t raw[6];
    if (reg_read(dev, hi2c, BMP280_REG_DATA, raw, sizeof(raw)) != 0)
    {
        return -1;
    }

    /* Burst read: 0xF7-0xF9 = pressure, 0xFA-0xFC = temperature (20-bit each) */
    int32_t adc_P = (int32_t)((uint32_t)raw[0] << 12 | (uint32_t)raw[1] << 4 | raw[2] >> 4);
    int32_t adc_T = (int32_t)((uint32_t)raw[3] << 12 | (uint32_t)raw[4] << 4 | raw[5] >> 4);

    /* Temperature compensation — updates t_fine (required for pressure) */
    int32_t v1 = ((((adc_T >> 3) - ((int32_t)dev->dig_T1 << 1))) * (int32_t)dev->dig_T2) >> 11;
    int32_t v2 = (((((adc_T >> 4) - (int32_t)dev->dig_T1) *
                    ((adc_T >> 4) - (int32_t)dev->dig_T1)) >> 12) *
                  (int32_t)dev->dig_T3) >> 14;
    dev->t_fine = v1 + v2;

    /* Pressure compensation — int64 path from BMP280 datasheet §4.2.3 */
    int64_t p1 = (int64_t)dev->t_fine - 128000;
    int64_t p2 = p1 * p1 * (int64_t)dev->dig_P6;
    p2 += (p1 * (int64_t)dev->dig_P5) << 17;
    p2 += (int64_t)dev->dig_P4 << 35;
    p1  = ((p1 * p1 * (int64_t)dev->dig_P3) >> 8) + ((p1 * (int64_t)dev->dig_P2) << 12);
    p1  = (((int64_t)1 << 47) + p1) * (int64_t)dev->dig_P1 >> 33;

    if (p1 == 0)
    {
        *pressure_pa = 0U;
        return 0;
    }

    int64_t p = 1048576 - adc_P;
    p = (((p << 31) - p2) * 3125) / p1;
    p1 = ((int64_t)dev->dig_P9 * (p >> 13) * (p >> 13)) >> 25;
    p2 = ((int64_t)dev->dig_P8 * p) >> 19;
    p  = ((p + p1 + p2) >> 8) + ((int64_t)dev->dig_P7 << 4);

    *pressure_pa = (uint32_t)(p >> 8); /* Pa */
    return 0;
}
