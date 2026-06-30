#ifndef AHT20_H
#define AHT20_H

#include <stdint.h>
#include "main.h"

/**
 * Initialize AHT20 sensor. Call once after I2C is ready.
 * Returns 0 on success, -1 on I2C error.
 */
int AHT20_Init(I2C_HandleTypeDef *hi2c);

/**
 * Send measurement trigger command. Wait at least 80 ms before calling AHT20_Read.
 * Returns 0 on success, -1 on I2C error.
 */
int AHT20_TriggerMeasurement(I2C_HandleTypeDef *hi2c);

/**
 * Read measurement result.
 * @param temp_d10  temperature in 0.1 °C, signed  (e.g. 235 = 23.5 °C)
 * @param hum_d10   humidity in 0.1 %, unsigned     (e.g. 456 = 45.6 %)
 * Returns 0 on success, -1 if sensor busy or I2C error.
 */
int AHT20_Read(I2C_HandleTypeDef *hi2c, int16_t *temp_d10, uint16_t *hum_d10);

#endif /* AHT20_H */