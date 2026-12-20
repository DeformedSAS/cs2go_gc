#pragma once

// Finds netvar offsets (like m_iObserverMode) by walking the 32-bit client's RecvTables,
// so fplegs doesn't have to guess them. Header-only and independent of how memory is read:
// the caller passes a reader, which in the game reads real memory (with SEH) and in tests
// reads a fake table tree.
//
// Layouts (32-bit Source engine, public):
//   ClientClass : +0x08 m_pNetworkName, +0x0C m_pRecvTable, +0x10 m_pNext
//   RecvTable   : +0x00 m_pProps, +0x04 m_nProps, +0x0C m_pNetTableName
//   RecvProp    : sizeof 0x3C, +0x00 m_pVarName, +0x04 m_RecvType, +0x28 m_pDataTable, +0x2C m_Offset

#include <cstdint>
#include <string>

namespace FpNetvar
{

constexpr uint32_t kClass_NetworkName = 0x08;
constexpr uint32_t kClass_RecvTable = 0x0C;
constexpr uint32_t kClass_Next = 0x10;

constexpr uint32_t kTable_Props = 0x00;
constexpr uint32_t kTable_NumProps = 0x04;
constexpr uint32_t kTable_Name = 0x0C;

constexpr uint32_t kProp_Name = 0x00;
constexpr uint32_t kProp_Type = 0x04;
constexpr uint32_t kProp_DataTable = 0x28;
constexpr uint32_t kProp_Offset = 0x2C;
constexpr uint32_t kProp_Size = 0x3C;

constexpr uint32_t kRecvType_DataTable = 6; // DPT_DataTable

constexpr int kMaxDepth = 12;
constexpr int kMaxClasses = 4096;
constexpr int kMaxProps = 4096;

// Reader must provide:
//   uint32_t U32(uint32_t addr) const;       // 0 if unreadable
//   std::string Str(uint32_t addr) const;    // "" if unreadable, capped length

// Offset of 'prop' inside 'table' (including nested tables), or false.
// Direct properties win over ones found in sub-tables.
template <class Reader>
bool FindProp(const Reader &rd, uint32_t table, const char *prop, uint32_t baseOffset, int depth, uint32_t &out)
{
    if (!table || depth > kMaxDepth)
    {
        return false;
    }

    uint32_t props = rd.U32(table + kTable_Props);
    int32_t count = static_cast<int32_t>(rd.U32(table + kTable_NumProps));
    if (!props || count <= 0 || count > kMaxProps)
    {
        return false;
    }

    for (int32_t i = 0; i < count; ++i)
    {
        uint32_t p = props + static_cast<uint32_t>(i) * kProp_Size;
        if (rd.U32(p + kProp_Type) == kRecvType_DataTable)
        {
            continue;
        }

        if (rd.Str(rd.U32(p + kProp_Name)) == prop)
        {
            out = baseOffset + rd.U32(p + kProp_Offset);
            return true;
        }
    }

    for (int32_t i = 0; i < count; ++i)
    {
        uint32_t p = props + static_cast<uint32_t>(i) * kProp_Size;
        if (rd.U32(p + kProp_Type) != kRecvType_DataTable)
        {
            continue;
        }

        uint32_t sub = rd.U32(p + kProp_DataTable);
        if (FindProp(rd, sub, prop, baseOffset + rd.U32(p + kProp_Offset), depth + 1, out))
        {
            return true;
        }
    }

    return false;
}

// RecvTable of the class with this network name (e.g. "CCSPlayer") from the head of the
// ClientClass list (IBaseClientDLL::GetAllClasses), or 0.
template <class Reader>
uint32_t FindClassTable(const Reader &rd, uint32_t classListHead, const char *networkName)
{
    uint32_t cc = classListHead;
    for (int i = 0; cc && i < kMaxClasses; ++i)
    {
        if (rd.Str(rd.U32(cc + kClass_NetworkName)) == networkName)
        {
            return rd.U32(cc + kClass_RecvTable);
        }

        cc = rd.U32(cc + kClass_Next);
    }

    return 0;
}

} // namespace FpNetvar
