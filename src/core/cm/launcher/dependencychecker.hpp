/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_LAUNCHER_DEPENDENCYCHECKER_HPP_
#define AOS_CORE_CM_LAUNCHER_DEPENDENCYCHECKER_HPP_

#include <core/common/tools/memory.hpp>

#include "imageinfoprovider.hpp"
#include "instancemanager.hpp"

namespace aos::cm::launcher {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * Gets item config of image index.
 *
 * Runtime dependencies don't depend on the platform, so the item config of the first manifest which has it is taken.
 *
 * @param imageInfoProvider image info provider.
 * @param indexDigest image index digest.
 * @param[out] imageIndex image index.
 * @param[out] itemConfig item config.
 * @return Error.
 */
Error GetIndexItemConfig(ImageInfoProvider& imageInfoProvider, const String& indexDigest, oci::ImageIndex& imageIndex,
    oci::ItemConfig& itemConfig);

/**
 * Checks if item matches runtime dependency.
 *
 * @param dependency runtime dependency.
 * @param type item type.
 * @param itemID item ID.
 * @param version item version.
 * @return bool.
 */
bool MatchDependency(
    const oci::RuntimeDependency& dependency, UpdateItemType type, const String& itemID, const String& version);

/**
 * Checks runtime dependencies of instances to run.
 */
class DependencyChecker {
public:
    /**
     * Initializes dependency checker.
     *
     * @param allocator allocator to use for temporary objects.
     * @param instanceManager instance manager.
     * @param imageInfoProvider image info provider.
     */
    void Init(AllocatorItf& allocator, InstanceManager& instanceManager, ImageInfoProvider& imageInfoProvider);

    /**
     * Checks runtime dependencies of instances.
     *
     * An item fails if one of its dependencies is missing in the instances to run, if it is a part of a dependency
     * cycle or if one of its dependencies fails. Instances of failed items are scheduled with an error, so they are
     * not scheduled to nodes.
     *
     * @param instances instances to run.
     * @return Error.
     */
    Error CheckDependencies(Array<SharedPtr<Instance>>& instances);

private:
    enum class VisitState : uint8_t { eNotVisited, eInProgress, eDone };

    struct Item {
        size_t                                         mInstanceIndex {};
        StaticArray<uint16_t, oci::cMaxNumRuntimeDeps> mDeps;
        Error                                          mError;
        VisitState                                     mVisitState {};
    };

    using ItemArray = StaticArray<Item, cMaxNumInstances>;

    Error CreateItems(const Array<SharedPtr<Instance>>& instances, ItemArray& items, Array<uint16_t>& instanceItems);
    Error ResolveDependencies(const Array<SharedPtr<Instance>>& instances, ItemArray& items);
    Error ResolveItemDependencies(
        const Array<SharedPtr<Instance>>& instances, const oci::ItemConfig& itemConfig, ItemArray& items, Item& item);
    Error FailCycles(const Array<SharedPtr<Instance>>& instances, ItemArray& items);
    void  FailDependents(const Array<SharedPtr<Instance>>& instances, ItemArray& items);

    AllocatorItf*      mAllocator {};
    InstanceManager*   mInstanceManager {};
    ImageInfoProvider* mImageInfoProvider {};
};

/** @}*/

} // namespace aos::cm::launcher

#endif
