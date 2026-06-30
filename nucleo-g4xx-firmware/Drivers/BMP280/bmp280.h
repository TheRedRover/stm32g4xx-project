#ifndef BMP280_H
#define BMP280_H

#include <stdint.h>
#include "main.h"

typedef struct
{
    uint8_t  addr;    /* I2C address shifted left: (7-bit addr) << 1 */
    /* Calibration trimming parameters */
    uint16_t dig_T1;
    int16_t  dig_T2, dig_T3;
    uint16_t dig_P1;
    int16_t  dig_P2, dig_P3, dig_P4, dig_P5, dig_P6, dig_P7, dig_P8, dig_P9;
    /* Fine temperature value shared between temp and pressure compensation */
    int32_t  t_fine;
} bmp280_t;

/**
 * Initialize BMP280 in normal (continuous) measurement mode.
 * @param addr_7bit  I2C address: 0x76 (SDO→GND) or 0x77 (SDO→VCC)
 * Returns 0 on success, -1 on communication or chip-ID error.
 */
int BMP280_Init(bmp280_t *dev, I2C_HandleTypeDef *hi2c, uint8_t addr_7bit);

/**
 * Read compensated pressure from the BMP280.
 * @param pressure_pa  output: pressure in Pa (e.g. 101325 = 1013.25 hPa)
 * Returns 0 on success, -1 on I2C error.
 */
int BMP280_Read(bmp280_t *dev, I2C_HandleTypeDef *hi2c, uint32_t *pressure_pa);

#endif /* BMP280_H */
