#include "aht20.h"

#define AHT20_I2C_ADDR  (0x38U << 1)
#define AHT20_TIMEOUT   10U

int AHT20_Init(I2C_HandleTypeDef *hi2c)
{
    HAL_Delay(40U);

    uint8_t status;
    if (HAL_I2C_Master_Receive(hi2c, AHT20_I2C_ADDR, &status, 1U, AHT20_TIMEOUT) != HAL_OK)
    {
        return -1;
    }

    /* Bit 3 = calibrated. If not set, send init command. */
    if (!(status & 0x08U))
    {
        uint8_t init_cmd[3] = {0xBEU, 0x08U, 0x00U};
        if (HAL_I2C_Master_Transmit(hi2c, AHT20_I2C_ADDR, init_cmd, 3U, AHT20_TIMEOUT) != HAL_OK)
        {
            return -1;
        }
        HAL_Delay(10U);
    }

    return 0;
}

int AHT20_TriggerMeasurement(I2C_HandleTypeDef *hi2c)
{
    uint8_t cmd[3] = {0xACU, 0x33U, 0x00U};
    return (HAL_I2C_Master_Transmit(hi2c, AHT20_I2C_ADDR, cmd, 3U, AHT20_TIMEOUT) == HAL_OK)
               ? 0
               : -1;
}

int AHT20_Read(I2C_HandleTypeDef *hi2c, int16_t *temp_d10, uint16_t *hum_d10)
{
    uint8_t data[6];
    if (HAL_I2C_Master_Receive(hi2c, AHT20_I2C_ADDR, data, 6U, AHT20_TIMEOUT) != HAL_OK)
    {
        return -1;
    }

    /* Bit 7 of status byte = busy */
    if (data[0] & 0x80U)
    {
        return -1;
    }

    /* 20-bit raw values packed in bytes 1-5 */
    uint32_t raw_hum  = ((uint32_t)data[1] << 12) |
                        ((uint32_t)data[2] <<  4) |
                        (data[3] >> 4);
    uint32_t raw_temp = ((uint32_t)(data[3] & 0x0FU) << 16) |
                        ((uint32_t)data[4] <<  8) |
                        data[5];

    /* temp [°C] = raw / 2^20 * 200 - 50  →  temp_d10 = raw * 2000 / 2^20 - 500 */
    *temp_d10 = (int16_t)((raw_temp * 2000UL) >> 20) - 500;

    /* hum [%]  = raw / 2^20 * 100         →  hum_d10  = raw * 1000 / 2^20       */
    *hum_d10  = (uint16_t)((raw_hum * 1000UL) >> 20);

    return 0;
}
