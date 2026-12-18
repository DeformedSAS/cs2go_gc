#pragma once

class CMsgSOCacheSubscribed;
class CMsgCs2goPlayerLoadouts_Player;

// pulls every equipped item out of a client's so cache and turns them into preview blocks.
// questid carries a bit mask of the teams the item is equipped for, see cs2go_messages.proto
void BuildEquippedItemPreviews(const CMsgSOCacheSubscribed &cache, uint64_t steamId, CMsgCs2goPlayerLoadouts_Player &player);
