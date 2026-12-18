#pragma once

void Cs2HudStart();

// the equipped items of everyone on the server, a serialized CCSUsrMsg_EndOfMatchAllPlayersData. called from the
// gc thread, the hud puts it where the client keeps the real one. an empty buffer takes it back out
void Cs2HudSetAllPlayersData(const void *data, uint32_t size);
