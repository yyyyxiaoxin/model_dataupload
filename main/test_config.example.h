#pragma once

#define TEST_SERVER_URL "https://replace-with-model-gateway"
#define TEST_DEVICE_ID "glove-left-001"
#define TEST_HAND "left"
#define TEST_SESSION "test-session-001"
// Obtain the access token from the project owner; do not publish it in a ZIP.
#define TEST_TOKEN "REPLACE_WITH_ACCESS_TOKEN"

// Only used by the recorder validation build. Use its HTTPS URL and separate bearer token.
#define GLOVE_VALIDATION_URL "https://yeyouzzz.cn/imu/validate"
#define GLOVE_VALIDATION_TOKEN ""

// Optional paired glasses Wi-Fi STA MAC (six bytes).
#define DEMO_GLASS_MAC {0,0,0,0,0,0}

// Define DEMO_RADIO_KEY privately as 16 random bytes shared by this pair. See DEMO.md.
