//=============================================================================//
//
// Purpose: pak page allocation and alignment
//
//=============================================================================//
#include "tier0/dbg.h"
#include "rtech/ipakfile.h"
#include "pakstate.h"
#include "pakalloc.h"

//-----------------------------------------------------------------------------
// rejects a pak whose page or slab alignment is not a power of two; ALIGN_VALUE
// with 0 collapses the running slab size and later pages overrun the buffer
//-----------------------------------------------------------------------------
bool Pak_ValidateAlignments(const PakFile_s* const pak)
{
    for (uint32_t i = 0; i < pak->GetPageCount(); ++i)
    {
        const uint32_t align = pak->memoryData.pageHeaders[i].pageAlignment;
        if (align == 0 || align > PAK_MAX_ALIGNMENT || !IsPowerOfTwo(align))
        {
            Warning(eDLL_T::RTECH, "[PAK-SLAB] page %u has alignment %u in '%s'\n", i, align, pak->GetName());
            return false;
        }
    }

    for (uint16_t i = 0; i < pak->GetSlabCount(); ++i)
    {
        const int align = pak->GetSlabHeader(i)->dataAlignment;
        if (align <= 0 || align > PAK_MAX_ALIGNMENT || !IsPowerOfTwo(align))
        {
            Warning(eDLL_T::RTECH, "[PAK-SLAB] slab %hu has alignment %d in '%s'\n", i, align, pak->GetName());
            return false;
        }
    }

    return true;
}

//-----------------------------------------------------------------------------
// aligns the slab headers for each asset type
//-----------------------------------------------------------------------------
bool Pak_AlignSlabHeaders(PakFile_s* const pak, PakSlabDescriptor_s* const desc)
{
    uint64_t headersSize = 0;
    uint32_t slabHeaderAlignment = desc->slabAlignmentForType[SF_HEAD];

    for (uint8_t i = 0; i < PAK_MAX_TRACKED_TYPES; ++i)
    {
        const PakAssetBinding_s& binding = g_pakGlobals->assetBindings[i];

        if (!desc->assetTypeCount[i])
            continue;

        assert(binding.headerAlignment > 0 && IsPowerOfTwo(binding.headerAlignment));
        const uint64_t nAligned = ALIGN_VALUE(headersSize, static_cast<uint64_t>(binding.headerAlignment));
        const uint64_t nStruct = binding.structSize;
        const uint64_t nCount = desc->assetTypeCount[i];
        if (nStruct != 0 && nCount > (PAK_MAX_HEAD_SLAB / nStruct))
        {
            Warning(eDLL_T::RTECH, "[PAK-SLAB] type %u header slab exceeds %llu in '%s'\n",
                i, PAK_MAX_HEAD_SLAB, pak->GetName());
            return false;
        }

        const uint64_t nSlotBytes = nCount * nStruct;
        if (nAligned > PAK_MAX_HEAD_SLAB || nSlotBytes > PAK_MAX_HEAD_SLAB - nAligned)
        {
            Warning(eDLL_T::RTECH, "[PAK-SLAB] type %u header slab exceeds %llu in '%s'\n",
                i, PAK_MAX_HEAD_SLAB, pak->GetName());
            return false;
        }

        pak->memoryData.unkAssetTypeBindingSizes[i] = nAligned;
        headersSize = nAligned + nSlotBytes;

        desc->slabSizeForType[SF_HEAD] = headersSize;

        slabHeaderAlignment = Max(slabHeaderAlignment, binding.headerAlignment);
        desc->slabAlignmentForType[SF_HEAD] = slabHeaderAlignment;
    }

    // Headers are copied at headerSize but packed at structSize. The extra bytes
    // still have to land in the slab when every structSize is 0, or the copy
    // target is a null header buffer.
    uint64_t tailSlack = 0;
    for (uint32_t i = 0; i < pak->GetAssetCount(); ++i)
    {
        const PakAsset_s& asset = pak->memoryData.assetEntries[i];
        if (asset.headerSize > PAK_MAX_ASSET_HEADER)
        {
            Warning(eDLL_T::RTECH, "[PAK-SLAB] asset %u header %u exceeds %u in '%s'\n",
                i, asset.headerSize, PAK_MAX_ASSET_HEADER, pak->GetName());
            return false;
        }

        const uint32_t structSize = g_pakGlobals->assetBindings[asset.HashTableIndexForAssetType()].structSize;
        if (asset.headerSize > structSize)
            tailSlack = Max<uint64_t>(tailSlack, static_cast<uint64_t>(asset.headerSize) - structSize);
    }

    if (tailSlack)
    {
        const uint64_t nHave = desc->slabSizeForType[SF_HEAD];
        if (tailSlack > PAK_MAX_HEAD_SLAB || nHave > PAK_MAX_HEAD_SLAB - tailSlack)
        {
            Warning(eDLL_T::RTECH, "[PAK-SLAB] header slab exceeds %llu in '%s'\n",
                PAK_MAX_HEAD_SLAB, pak->GetName());
            return false;
        }

        desc->slabSizeForType[SF_HEAD] = nHave + tailSlack;
    }

    return true;
}

//-----------------------------------------------------------------------------
// aligns each individual non-header segment
//-----------------------------------------------------------------------------
void Pak_AlignSlabData(PakFile_s* const pak, PakSlabDescriptor_s* const desc)
{
    for (uint16_t i = 0; i < pak->GetSlabCount(); ++i)
    {
        const PakSlabHeader_s* const slabHeader = pak->GetSlabHeader(i);
        const uint8_t slabType = slabHeader->typeFlags & (SF_CPU | SF_TEMP);

        if (slabType != SF_HEAD) // if not a header slab
        {
            // should this be a hard error on release?
            // slab alignment must not be 0 and must be a power of two
            assert(slabHeader->dataAlignment > 0 && IsPowerOfTwo(slabHeader->dataAlignment));
            const size_t alignedSlabSize = ALIGN_VALUE(desc->slabSizeForType[slabType], static_cast<size_t>(slabHeader->dataAlignment));

            desc->slabSizes[i] = alignedSlabSize;
            desc->slabSizeForType[slabType] = alignedSlabSize + slabHeader->dataSize;

            // check if this slab's alignment is higher than the previous highest for this type
            // if so, increase the alignment to accommodate this slab
            desc->slabAlignmentForType[slabType] = Max(desc->slabAlignmentForType[slabType], slabHeader->dataAlignment);
        }
    }
}

//-----------------------------------------------------------------------------
// copy's pages into pre-allocated and aligned slabs
//-----------------------------------------------------------------------------
void Pak_CopyPagesToSlabs(PakFile_s* const pak, PakLoadedInfo_s* const loadedInfo, PakSlabDescriptor_s* const desc)
{
    for (uint32_t i = 0; i < pak->GetPageCount(); ++i)
    {
        const PakPageHeader_s* const pageHeader = pak->GetPageHeader(i);
        const uint32_t slabIndex = pageHeader->slabIndex;
        if (slabIndex >= pak->GetSlabCount() || slabIndex >= PAK_MAX_SLABS)
        {
            Warning(eDLL_T::RTECH, "[PAK-SLAB] bad slabIndex %u (count %hu) in '%s'\n",
                slabIndex, pak->GetSlabCount(), pak->GetName());
            loadedInfo->status = PakStatus_e::PAK_STATUS_ERROR;
            return;
        }

        const PakSlabHeader_s* const slabHeader = pak->GetSlabHeader(slabIndex);
        const int typeFlags = slabHeader->typeFlags;

        // check if header page
        if ((typeFlags & (SF_CPU | SF_TEMP)) != 0)
        {
            // align the slab's current size to the alignment of the new page to get copied in
            // this ensures that the location holding the page is aligned as required
            // 
            // since the slab will always have alignment equal to or greater than the page, and that alignment will always be a power of 2
            // the page does not have to be aligned to the same alignment as the slab, as aligning it to its own alignment is sufficient as long as
            // every subsequent page does the same thing
            const size_t alignedSlabSize = ALIGN_VALUE(desc->slabSizes[slabIndex], static_cast<size_t>(pageHeader->pageAlignment));

            // The type buffer was sized from the slab headers; pages summing past it would be
            // copied outside the allocation. A well-formed pak always fits.
            const int slabType = typeFlags & (SF_CPU | SF_TEMP);
            if (alignedSlabSize + pageHeader->dataSize > desc->slabSizeForType[slabType])
            {
                Warning(eDLL_T::RTECH, "[PAK-SLAB] page %u (%u bytes) overruns slab type %d (%zu bytes) in '%s'\n",
                    i, pageHeader->dataSize, slabType, desc->slabSizeForType[slabType], pak->GetName());
                loadedInfo->status = PakStatus_e::PAK_STATUS_ERROR;
                return;
            }

            // get a pointer to the newly aligned location within the slab for this page
            pak->memoryData.memPageBuffers[i] = reinterpret_cast<uint8_t*>(loadedInfo->slabBuffers[typeFlags & (SF_CPU | SF_TEMP)]) + alignedSlabSize;

            // update the slab size to reflect the new alignment and page size
            desc->slabSizes[slabIndex] = alignedSlabSize + pak->memoryData.pageHeaders[i].dataSize;
        }
        else
        {
            // all headers go into one slab and are dealt with separately in Pak_ProcessPakFile
            // since headers must be copied individually into a buffer that is big enough for the "native class" version of the header
            // instead of just the file version
            pak->memoryData.memPageBuffers[i] = reinterpret_cast<uint8_t*>(loadedInfo->slabBuffers[SF_HEAD]);
        }
    }
}
