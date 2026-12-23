
// Code for NULA CAN (ESP32-S3-WROOM-1 + TJA1441A CAN transceiver)
#pragma once

// Include required libs
#include <Arduino.h>
#include <EEPROM.h>
#include <WiFi.h>
#include <Adafruit_NeoPixel.h>
#include "Wire.h"
#include "esp_twai.h"
#include "esp_twai_onchip.h"

// Configure EEPROM parameters
#define EEPROM_SIZE 16
int boardHasBeenConfigured = 112; // This symbolic value
int eepromAddress = 0;            // will be written at this address
// If read back, it will mean that the device has previously been tested
// If required to test again, change the first value to some other number

const char* ssid = "Soldered-testingPurposes";
const char* pass = "Testing443";

// Configure WSLED parameters
Adafruit_NeoPixel pixels(1, 6); // WSLED object, the NeoPixel is on IO6
int brightness = 5;              // how bright the LED is
int fadeAmount = 1;              // How much to increment/decrement the brightness when fading
int maxBrightness = 40;          // Maximum brightness level
// RGB components of the color #5b2379 (Soldered purple)
int rBase = 91;  // Red component (5b in hex)
int gBase = 35;  // Green component (23 in hex)
int bBase = 121; // Blue component (79 in hex)

// The USER button on NULA CAN
int buttonPin = 0;

// Configure CAN parameters
// The bitrate and IDs must match the ones in NULA_CAN_Responder.ino!
const gpio_num_t canTxPin = GPIO_NUM_5;
const gpio_num_t canRxPin = GPIO_NUM_4;
const uint32_t canBitrate = 500000;
const uint32_t canPingId = 0x100;
const uint32_t canPongId = 0x101;
const int canPingCount = 10;       // Every one of these pings must be answered
const int canReplyTimeoutMs = 100; // How long to wait for each answer

struct CanMessage
{
    uint32_t id;
    uint8_t length;
    uint8_t data[8];
};

QueueHandle_t canRxQueue;
volatile bool canSent;

/**
 * @brief Function to test if a follower (slave) device is connected over I2C
 *
 * @param easyCaddr the I2C address to test (default is 0x30)
 * @return true if it's successful and the device responded
 * @return false if it failed and the device is not connected
 */
bool scanI2CDevice(uint8_t easyCaddr)
{
    Wire.begin(); // Initialize the I2C bus
    Wire.beginTransmission(easyCaddr);
    uint8_t error = Wire.endTransmission();

    if (error == 0)
        // Device found
        return true;
    else
        // No device found
        return false;
}

// Called by the driver for each received frame: copy it into a queue for testCAN()
bool onCanRxDone(twai_node_handle_t handle, const twai_rx_done_event_data_t *event, void *ctx)
{
    CanMessage msg;
    twai_frame_t frame = {};
    frame.buffer = msg.data;
    frame.buffer_len = sizeof(msg.data);
    BaseType_t taskWoken = pdFALSE;
    if (twai_node_receive_from_isr(handle, &frame) == ESP_OK)
    {
        msg.id = frame.header.id;
        msg.length = frame.header.dlc;
        xQueueSendFromISR(canRxQueue, &msg, &taskWoken);
    }
    return taskWoken == pdTRUE;
}

// Called by the driver when a frame was acknowledged by another node, or failed
bool onCanTxDone(twai_node_handle_t handle, const twai_tx_done_event_data_t *event, void *ctx)
{
    canSent = event->is_tx_success;
    return false;
}

/**
 * @brief Function to test CAN by pinging a NULA CAN running NULA_CAN_Responder.ino
 *
 * @note Every ping carries random data and the responder must send it back inverted, so
 * neither our own frame nor an old answer can be mistaken for a valid one
 *
 * @return true if every ping was answered correctly
 * @return false if the CAN controller didn't start or any answer was missing or wrong
 */
bool testCAN()
{
    canRxQueue = xQueueCreate(8, sizeof(CanMessage));

    twai_onchip_node_config_t config = {};
    config.io_cfg.tx = canTxPin;
    config.io_cfg.rx = canRxPin;
    config.io_cfg.quanta_clk_out = GPIO_NUM_NC;
    config.io_cfg.bus_off_indicator = GPIO_NUM_NC;
    config.bit_timing.bitrate = canBitrate;
    config.tx_queue_depth = 1;
    config.fail_retry_cnt = 0; // Send each ping once, a retry would hide a bad connection

    twai_event_callbacks_t callbacks = {};
    callbacks.on_rx_done = onCanRxDone;
    callbacks.on_tx_done = onCanTxDone;

    twai_node_handle_t node;
    if (canRxQueue == NULL || twai_new_node_onchip(&config, &node) != ESP_OK ||
        twai_node_register_event_callbacks(node, &callbacks, NULL) != ESP_OK || twai_node_enable(node) != ESP_OK)
    {
        Serial.println("CAN controller failed to start!");
        return false;
    }

    // Static because the driver keeps using them if a transmission gets stuck
    static uint8_t ping[8];
    static twai_frame_t frame;
    frame.header.id = canPingId;
    frame.header.dlc = sizeof(ping);
    frame.buffer = ping;
    frame.buffer_len = sizeof(ping);

    int acknowledged = 0;
    int answered = 0;
    for (int i = 0; i < canPingCount; i++)
    {
        esp_fill_random(ping, sizeof(ping));
        xQueueReset(canRxQueue);
        canSent = false;
        if (twai_node_transmit(node, &frame, canReplyTimeoutMs) != ESP_OK ||
            twai_node_transmit_wait_all_done(node, canReplyTimeoutMs) != ESP_OK)
            break; // The bus is stuck, no point in continuing
        if (!canSent)
            continue; // Nobody acknowledged the ping
        acknowledged++;

        CanMessage reply;
        if (xQueueReceive(canRxQueue, &reply, pdMS_TO_TICKS(canReplyTimeoutMs)) != pdTRUE)
            continue; // Nobody answered the ping
        bool valid = reply.id == canPongId && reply.length == sizeof(ping);
        for (size_t j = 0; valid && j < sizeof(ping); j++)
            valid = reply.data[j] == (uint8_t)~ping[j];
        if (valid)
            answered++;
    }

    twai_node_disable(node);
    twai_node_delete(node);

    Serial.printf("CAN pings sent: %d, acknowledged: %d, answered correctly: %d\n", canPingCount, acknowledged,
                  answered);
    return answered == canPingCount;
}

/**
 * @brief Function to blink the onboard LED red if there's an error
 *
 * @note This function doesn't return!
 *
 */
void blinkRedAndHalt()
{
    Serial.println("ERROR! Test FAILED!");
    // Blink LED red infinitely - something's wrong
    while (true)
    {
        pixels.setPixelColor(0, pixels.Color(0x20, 0, 0)); // Set the color to red
        pixels.show();
        delay(400);
        pixels.clear();
        pixels.show();
        delay(400);
    }
}

/**
 * @brief The setup and test specific for NULA CAN (ESP32-S3)
 *
 * @param easyCaddr the easyC address to test
 * @param buttonPressTimeoutMs How many ms to wait for button press before blocking the code
 * @param wifiTimeoutMs How many ms to wait for the WiFi connection before blocking the code
 */
void boardSpecificSetup(uint8_t easyCaddr, unsigned long buttonPressTimeoutMs, unsigned long wifiTimeoutMs)
{
    pixels.begin(); // Init NeoPixel

    // Check if value has previously been entered in EEPROM
    EEPROM.begin(EEPROM_SIZE);
    int eepromReadValue;
    EEPROM.get(eepromAddress, eepromReadValue);
    if (eepromReadValue == boardHasBeenConfigured)
    {
        // This device was tested before
        // Go straight to loop
        return;
    }

    // Set BLUE LED to signify test begin
    pixels.setPixelColor(0, pixels.Color(0x01, 0x01, 0x23));
    pixels.show();

    // We are now entering first-time test code
    // So, Serial can init from this point on as the user won't see this
    Serial.begin(115200); // Init Serial for debugging
    while (!Serial)
        ; // Wait until Serial is available

    // Print debug messages
    Serial.println("NULA CAN test begin!");
    delay(20);

    Serial.println("Qwiic test start!");
    // Test I2C
    if (!scanI2CDevice(easyCaddr))
    {
        // I2C failed
        Serial.println("Qwiic test failed!");

        char addrBuffer[60];
        // Format the address as a hexadecimal string
        sprintf(addrBuffer, "The test address is: 0x%02X", easyCaddr);
        Serial.println(addrBuffer);

        sprintf(addrBuffer, "Is an I2C device using address 0x%02X connected over easyC?", easyCaddr);
        Serial.println(addrBuffer);

        blinkRedAndHalt();
    }

    Serial.println("Qwiic test OK!");

    Serial.println("CAN test start!");
    if (!testCAN())
    {
        Serial.println("CAN test failed!");
        Serial.println("Is the CAN responder powered over USB and are CANH, CANL and GND connected?");
        blinkRedAndHalt();
    }
    Serial.println("CAN test OK!");

    // Show GREEN LED so the tester can see that CAN passed, then go back to BLUE for the next test
    pixels.setPixelColor(0, pixels.Color(0, 0x20, 0));
    pixels.show();
    delay(500);
    pixels.setPixelColor(0, pixels.Color(0x01, 0x01, 0x23));
    pixels.show();

    Serial.print("Connecting to WiFi...");

    // Connect to the WiFi network.
    WiFi.mode(WIFI_MODE_STA);
    WiFi.begin(ssid, pass);

    // Set up timeout for wifi connection
    unsigned long startTime = millis();

    while (WiFi.status() != WL_CONNECTED)
    {
        delay(500);
        Serial.print(".");
        if (millis() - startTime > wifiTimeoutMs)
        {
            Serial.println("\nWiFi test failed!");
            blinkRedAndHalt(); // Call function if timeout occurs
        }
    }
    Serial.println("\nWiFi Test Passed!");

    WiFi.disconnect();

    // All tests OK!
    // Wait for button press and blink LED
    pinMode(buttonPin, INPUT_PULLUP);

    Serial.println("Press USER button!");
    // Set up timeout for button press
    startTime = millis();
    unsigned long lastBlink = millis();
    bool ledState = false;
    // Poll the button continuously - the blinking is non-blocking so no press can be missed
    while (digitalRead(buttonPin) == 1)
    {
        // Blink the LED blue every 100ms without blocking the button polling
        if (millis() - lastBlink >= 100)
        {
            lastBlink = millis();
            ledState = !ledState;
            if (ledState)
                pixels.setPixelColor(0, pixels.Color(0x01, 0x01, 0x23));
            else
                pixels.clear();
            pixels.show();
        }

        // Check for timeout
        if (millis() - startTime > buttonPressTimeoutMs)
        {
            Serial.println("USER button test failed!");
            blinkRedAndHalt(); // Call function if timeout occurs
        }

        delay(1); // Short delay to keep the polling loop from hogging the CPU
    }

    // Debounce the press and wait for release so the button state is settled
    delay(30);
    while (digitalRead(buttonPin) == 0)
        ;

    Serial.println("Button pressed!");
    Serial.println("Test complete!");

    // Now save into EEPROM that the board has been previously configured
    EEPROM.put(eepromAddress, boardHasBeenConfigured);
    EEPROM.commit();
}

/**
 * @brief Loop function which fades the LED for NULA CAN
 */
void boardSpecificLoop()
{
    // Calculate scaled RGB values based on brightness
    int rScaled = (rBase * brightness) / maxBrightness;
    int gScaled = (gBase * brightness) / maxBrightness;
    int bScaled = (bBase * brightness) / maxBrightness;

    // Set the color of the WS2812 LED
    pixels.setPixelColor(0, pixels.Color(rScaled, gScaled, bScaled));
    pixels.show();

    // Adjust brightness for fading effect
    brightness += fadeAmount;

    // Reverse direction at the ends of the fade
    if (brightness <= 0 || brightness >= maxBrightness)
    {
        fadeAmount = -fadeAmount;
    }

    delay(30); // Wait to see the dimming effect
}
