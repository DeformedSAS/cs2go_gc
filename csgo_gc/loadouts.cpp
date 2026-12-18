#include "stdafx.h"
#include "loadouts.h"
#include "gc_const_csgo.h"
#include "item_schema_const.h"

#include "base_gcmessages.pb.h"
#include "cs2go_messages.pb.h"
#include "cstrike15_gcmessages.pb.h"
#include "gcsdk_gcmessages.pb.h"

namespace
{

bool AttributeFloat(const CSOEconItemAttribute &attribute, float &value)
{
    // attributes are stored as raw bytes
    if (attribute.has_value_bytes() && attribute.value_bytes().size() == sizeof(float))
    {
        memcpy(&value, attribute.value_bytes().data(), sizeof(float));
        return true;
    }

    return false;
}

void FillPreview(const CSOEconItem &item, uint64_t steamId, CEconItemPreviewDataBlock &block)
{
    block.set_accountid(static_cast<uint32_t>(steamId & 0xffffffff));
    block.set_itemid(item.id());
    block.set_defindex(item.def_index());
    block.set_rarity(item.rarity());
    block.set_quality(item.quality());
    block.set_inventory(item.inventory());
    block.set_origin(item.origin());

    if (item.has_custom_name())
    {
        block.set_customname(item.custom_name());
    }

    for (const CSOEconItemAttribute &attribute : item.attribute())
    {
        float value;
        if (!AttributeFloat(attribute, value))
        {
            continue;
        }

        switch (static_cast<AttributeDefIndex>(attribute.def_index()))
        {
        case AttributeDefIndex::TexturePrefab:
            block.set_paintindex(static_cast<uint32_t>(value));
            break;

        case AttributeDefIndex::TextureSeed:
            block.set_paintseed(static_cast<uint32_t>(value));
            break;

        case AttributeDefIndex::TextureWear:
        {
            // the game's preview data stores the float itself
            uint32_t bits;
            memcpy(&bits, &value, sizeof(bits));
            block.set_paintwear(bits);
            break;
        }

        default:
            break;
        }
    }

    // the teams it is equipped for
    uint32_t teams = 0;
    for (const CSOEconItemEquipped &equipped : item.equipped_state())
    {
        if (equipped.new_class() < 32)
        {
            teams |= 1u << equipped.new_class();
        }
    }

    block.set_questid(teams);
}

}

void BuildEquippedItemPreviews(const CMsgSOCacheSubscribed &cache, uint64_t steamId, CMsgCs2goPlayerLoadouts_Player &player)
{
    player.set_steamid(steamId);

    for (const CMsgSOCacheSubscribed_SubscribedType &type : cache.objects())
    {
        if (type.type_id() != SOTypeItem)
        {
            continue;
        }

        for (const std::string &data : type.object_data())
        {
            CSOEconItem item;
            if (!item.ParseFromString(data) || !item.equipped_state_size())
            {
                continue;
            }

            FillPreview(item, steamId, *player.add_items());
        }
    }
}
