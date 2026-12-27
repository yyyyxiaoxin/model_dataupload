#pragma once
#include <stdint.h>
// Encrypted unicast only. One short utterance fits an ESP-NOW v1 packet.
#define VOICE_MAGIC 0x31544c56u
enum { V_PING=1,V_PONG,V_START,V_RECORDING,V_STOP,V_DONE,V_FAILED };
typedef struct {
    uint32_t magic, id, op;
    char text[232];
} voice_packet_t;
