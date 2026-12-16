/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>
#include <core/common/tools/semver.hpp>

#include "dependencychecker.hpp"

namespace aos::cm::launcher {

namespace {

/***********************************************************************************************************************
 * Statics
 **********************************************************************************************************************/

Error CreateDependencyError(ErrorEnum code, const char* reason, const String& itemID)
{
    StaticString<cMaxErrorStrLen> msg;

    (void)msg.Append(reason).Append(": ").Append(itemID);

    return Error(code, msg.CStr());
}

} // namespace

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error GetIndexItemConfig(ImageInfoProvider& imageInfoProvider, const String& indexDigest, oci::ImageIndex& imageIndex,
    oci::ItemConfig& itemConfig)
{
    if (auto err = imageInfoProvider.GetImageIndex(indexDigest, imageIndex); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (const auto& manifest : imageIndex.mManifests) {
        if (imageInfoProvider.GetItemConfig(manifest, itemConfig).IsNone()) {
            return ErrorEnum::eNone;
        }
    }

    return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "item config not found"));
}

bool MatchDependency(
    const oci::RuntimeDependency& dependency, UpdateItemType type, const String& itemID, const String& version)
{
    if (type != dependency.mType || itemID != dependency.mItemID) {
        return false;
    }

    auto [match, err] = semver::MatchSemverRange(version, dependency.mVersions, dependency.mAllowPrerelease);

    return err.IsNone() && match;
}

void DependencyChecker::Init(
    AllocatorItf& allocator, InstanceManager& instanceManager, ImageInfoProvider& imageInfoProvider)
{
    mAllocator         = &allocator;
    mInstanceManager   = &instanceManager;
    mImageInfoProvider = &imageInfoProvider;
}

Error DependencyChecker::CheckDependencies(Array<SharedPtr<Instance>>& instances)
{
    LOG_DBG() << "Check dependencies" << Log::Field("numInstances", instances.Size());

    auto items         = MakeUnique<ItemArray>(mAllocator);
    auto instanceItems = MakeUnique<StaticArray<uint16_t, cMaxNumInstances>>(mAllocator);

    if (!items || !instanceItems) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = CreateItems(instances, *items, *instanceItems); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = ResolveDependencies(instances, *items); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = FailCycles(instances, *items); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    FailDependents(instances, *items);

    for (size_t i = 0; i < instances.Size(); i++) {
        const auto& item = (*items)[(*instanceItems)[i]];

        if (item.mError.IsNone()) {
            continue;
        }

        LOG_ERR() << "Instance dependencies failed" << Log::Field("instance", instances[i]->GetInfo().mInstanceIdent)
                  << Log::Field(item.mError);

        mInstanceManager->ScheduleInstance(instances[i], item.mError);
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

Error DependencyChecker::CreateItems(
    const Array<SharedPtr<Instance>>& instances, ItemArray& items, Array<uint16_t>& instanceItems)
{
    for (size_t i = 0; i < instances.Size(); i++) {
        const auto& ident = instances[i]->GetInfo().mInstanceIdent;

        auto item = items.FindIf([&instances, &ident](const Item& item) {
            const auto& itemIdent = instances[item.mInstanceIndex]->GetInfo().mInstanceIdent;

            return itemIdent.mItemID == ident.mItemID && itemIdent.mVersion == ident.mVersion;
        });

        if (item == items.end()) {
            if (auto err = items.EmplaceBack(); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }

            items.Back().mInstanceIndex = i;
            item                        = &items.Back();
        }

        if (auto err = instanceItems.PushBack(static_cast<uint16_t>(item - items.begin())); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error DependencyChecker::ResolveDependencies(const Array<SharedPtr<Instance>>& instances, ItemArray& items)
{
    auto imageIndex = MakeUnique<oci::ImageIndex>(mAllocator);
    auto itemConfig = MakeUnique<oci::ItemConfig>(mAllocator);

    if (!imageIndex || !itemConfig) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    for (auto& item : items) {
        const auto& info = instances[item.mInstanceIndex]->GetInfo();

        // Errors of loading the item are reported when the instances are scheduled to nodes.
        if (auto err = GetIndexItemConfig(*mImageInfoProvider, info.mIndexDigest, *imageIndex, *itemConfig);
            !err.IsNone()) {
            LOG_DBG() << "Can't get item config to check dependencies"
                      << Log::Field("itemID", info.mInstanceIdent.mItemID) << Log::Field(err);

            continue;
        }

        if (auto err = ResolveItemDependencies(instances, *itemConfig, items, item); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error DependencyChecker::ResolveItemDependencies(
    const Array<SharedPtr<Instance>>& instances, const oci::ItemConfig& itemConfig, ItemArray& items, Item& item)
{
    const auto& itemID = instances[item.mInstanceIndex]->GetInfo().mInstanceIdent.mItemID;

    for (const auto& dependency : itemConfig.mRuntimesDeps) {
        LOG_DBG() << "Resolve dependency" << Log::Field("itemID", itemID)
                  << Log::Field("dependencyType", dependency.mType) << Log::Field("dependency", dependency.mItemID)
                  << Log::Field("versions", dependency.mVersions) << Log::Field("condition", dependency.mCondition);

        if (auto err = semver::ValidateSemverRange(dependency.mVersions); !err.IsNone()) {
            item.mError = AOS_ERROR_WRAP(
                CreateDependencyError(ErrorEnum::eInvalidArgument, "invalid dependency versions", dependency.mItemID));

            return ErrorEnum::eNone;
        }

        auto depItem = items.FindIf([&instances, &dependency](const Item& candidate) {
            const auto& ident = instances[candidate.mInstanceIndex]->GetInfo().mInstanceIdent;

            return MatchDependency(dependency, ident.mType, ident.mItemID, ident.mVersion);
        });

        if (depItem == items.end()) {
            item.mError
                = AOS_ERROR_WRAP(CreateDependencyError(ErrorEnum::eNotFound, "missing dependency", dependency.mItemID));

            return ErrorEnum::eNone;
        }

        if (auto err = item.mDeps.PushBack(static_cast<uint16_t>(depItem - items.begin())); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error DependencyChecker::FailCycles(const Array<SharedPtr<Instance>>& instances, ItemArray& items)
{
    // Iterative depth-first search: an edge to an item which is in progress closes a cycle formed by the items on the
    // stack starting from that item.
    auto stack = MakeUnique<StaticArray<Pair<uint16_t, size_t>, cMaxNumInstances>>(mAllocator);
    if (!stack) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    for (size_t start = 0; start < items.Size(); start++) {
        if (items[start].mVisitState != VisitState::eNotVisited) {
            continue;
        }

        items[start].mVisitState = VisitState::eInProgress;

        if (auto err = stack->EmplaceBack(static_cast<uint16_t>(start), 0); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        while (!stack->IsEmpty()) {
            auto& top  = stack->Back();
            auto& item = items[top.mFirst];

            if (top.mSecond == item.mDeps.Size()) {
                item.mVisitState = VisitState::eDone;
                (void)stack->PopBack();

                continue;
            }

            auto next = item.mDeps[top.mSecond++];

            switch (items[next].mVisitState) {
            case VisitState::eNotVisited:
                items[next].mVisitState = VisitState::eInProgress;

                if (auto err = stack->EmplaceBack(next, 0); !err.IsNone()) {
                    return AOS_ERROR_WRAP(err);
                }

                break;

            case VisitState::eInProgress: {
                auto cycleStart
                    = stack->FindIf([next](const Pair<uint16_t, size_t>& entry) { return entry.mFirst == next; });

                for (auto it = cycleStart; it != stack->end(); ++it) {
                    auto& cycleItem = items[it->mFirst];

                    if (cycleItem.mError.IsNone()) {
                        cycleItem.mError = AOS_ERROR_WRAP(CreateDependencyError(ErrorEnum::eFailed, "cyclic dependency",
                            instances[cycleItem.mInstanceIndex]->GetInfo().mInstanceIdent.mItemID));
                    }
                }

                break;
            }

            default:
                break;
            }
        }
    }

    return ErrorEnum::eNone;
}

void DependencyChecker::FailDependents(const Array<SharedPtr<Instance>>& instances, ItemArray& items)
{
    // An item which depends on a failed item fails as well: repeat until no item fails on a pass.
    for (bool failed = true; failed;) {
        failed = false;

        for (auto& item : items) {
            if (!item.mError.IsNone()) {
                continue;
            }

            auto failedDep = item.mDeps.FindIf([&items](uint16_t dep) { return !items[dep].mError.IsNone(); });
            if (failedDep == item.mDeps.end()) {
                continue;
            }

            item.mError = AOS_ERROR_WRAP(CreateDependencyError(ErrorEnum::eFailed, "dependency failed",
                instances[items[*failedDep].mInstanceIndex]->GetInfo().mInstanceIdent.mItemID));
            failed      = true;
        }
    }
}

} // namespace aos::cm::launcher
