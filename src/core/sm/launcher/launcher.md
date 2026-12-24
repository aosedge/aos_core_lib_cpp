# Launcher

Launcher module aims to launch different types of Aos items, such as Aos services, components etc. This module
is responsible for launching items with respect to runtime dependencies on node start
and supervising items at runtime.

It uses different runtimes to run appropriate update item.

It implements the following interfaces:

* [aos::sm::launcher::LauncherItf](itf/launcher.hpp) - implements main launcher functionality to update Aos items;
* [aos::sm::launcher::InstanceStatusReceiverItf](itf/instancestatusreceiver.hpp) - to receive instances statuses
  from runtimes;
* [aos::sm::launcher::RuntimeInfoProviderItf](itf/runtimeinfoprovider.hpp) - to provide runtime info.
* [aos::monitoring::InstanceInfoProviderItf](../../common/monitoring/itf/instanceinfoprovider.hpp) - provides
  instance info: monitoring parameters, monitoring data, instance statuses. Also, it's capable of managing instance
  status events subscription and notifications and inherits the following interfaces:
  * [aos::instancestatusprovider::ProviderItf](../../common/instancestatusprovider/itf/instancestatusprovider.hpp) -
    providers instance statuses;
  * [aos::monitoring::InstanceParamsProviderItf](../../common/monitoring/itf/instanceparamsprovider.hpp) - provides
    instance monitoring parameters;
  * [aos::monitoring::InstanceMonitoringProviderItf](../../common/monitoring/itf/instancemonitoringprovider.hpp) -
    provides instance monitoring data.

It requires the following interfaces:

* [aos::sm::launcher::RuntimeItf](itf/runtime.hpp) - launch different kind of items on different runtimes, and
  provides instance monitoring data (implements `aos::monitoring::InstanceMonitoringProviderItf` interface);
* [aos::sm::launcher::StorageItf](itf/storage.hpp) - persistently store current instances;
* [aos::statushandler::HandlerItf](../../common/statushandler/itf/statushandler.hpp) - sets the node instances
  statuses in the status handler, which sends them to CM;
* [aos::iamclient::CurrentNodeInfoProviderItf](../../common/iamclient/itf/currentnodeinfoprovider.hpp) - provides the
  node ID of the instances statuses;
* [aos::sm::imagemanager::ImageManagerItf](../imagemanager/itf/imagemanager.hpp) - installs and removes update items,
  cancels the items being installed when the launcher is stopped;
* [aos::common::imagemanager::ItemStatusProviderItf](../../common/imagemanager/itf/itemstatusprovider.hpp) - provides
  the states of the stored update items;
* [aos::common::imagemanager::ItemInfoProviderItf](../../common/imagemanager/itf/iteminfoprovider.hpp) - provides the
  local paths of the blobs.

```mermaid
classDiagram
    direction LR

    class Launcher ["aos::sm::launcher::Launcher"] {
    }

    class LauncherItf ["aos::sm::launcher::LauncherItf"] {
        <<interface>>
    }

    class InstanceStatusReceiverItf ["aos::sm::launcher::InstanceStatusReceiverItf"] {
        <<interface>>
    }

    class RuntimeInfoProviderItf ["aos::sm::launcher::RuntimeInfoProviderItf"] {
        <<interface>>
    }

    class InstanceInfoProviderItf ["aos::monitoring::InstanceInfoProviderItf"] {
        <<interface>>
    }

    class InstanceStatusProviderItf["aos::instancestatusprovider::ProviderItf"] {
        <<interface>>
    }

    class InstanceParamsProviderItf["aos::monitoring::InstanceParamsProviderItf"] {
        <<interface>>
    }

    class InstanceMonitoringProviderItf["aos::monitoring::InstanceMonitoringProviderItf"] {
        <<interface>>
    }

    class RuntimeItf ["aos::sm::launcher::RuntimeItf"] {
        <<interface>>
    }

    class HandlerItf ["aos::statushandler::HandlerItf"] {
        <<interface>>
    }

    class StorageItf ["aos::sm::launcher::StorageItf"] {
        <<interface>>
    }

    Launcher ..|> LauncherItf
    Launcher ..|> InstanceStatusReceiverItf
    Launcher ..|> RuntimeInfoProviderItf
    Launcher ..|> InstanceInfoProviderItf
    InstanceInfoProviderItf ..|> InstanceStatusProviderItf
    InstanceInfoProviderItf ..|> InstanceParamsProviderItf
    InstanceInfoProviderItf ..|> InstanceMonitoringProviderItf
    RuntimeItf ..|> InstanceMonitoringProviderItf

    Launcher "1" --> "*" RuntimeItf
    Launcher ..> HandlerItf
    Launcher ..> StorageItf
```

## Initialization

On SM start, launcher gets items that should be started on this node from the storage and runs them the same way as
the run instances request does. Launcher sets the node instances statuses in the status handler before the start
returns, so the node list is set before `smclient` connects to CM. If there are no instances on the node, the list is
empty. After all items are updated, it sets the node instances statuses again.

```mermaid
sequenceDiagram
    participant statushandler
    participant launcher
    participant runtimes@{ "type" : "collections" }
    participant storage

    launcher ->> storage: GetAllInstancesInfos
    storage -->> launcher: instances

    launcher ->> statushandler: SetNodeInstancesStatuses(nodeID, statuses)

    loop instances
        launcher -->> launcher: addToCache

        launcher ->> runtimes: StartInstance
        runtimes -->> launcher: eActive
    end

    launcher ->> statushandler: SetNodeInstancesStatuses(nodeID, statuses)
```

Launcher processes instances in parallel using a thread pool.

## Run instances

The run instances request carries the full desired set of node instances. Launcher checks if previous launch is still
in progress. If so, it returns `eWrongState` error. Otherwise, it accepts the request, sets the initial node instances
statuses in the status handler and returns them synchronously. The list is set before the request is finished, so CM
gets it before the response:

* an instance that is kept unchanged has its current status;
* a new instance or an instance with modified parameters has the `eActivating` state;
* a persistent instance that isn't in the desired set is kept with its current status;
* an instance that is stopped isn't included.

Then launcher processes the request asynchronously. It stops the node instances that aren't in the desired set, except
the persistent ones, and the instances with modified parameters, and removes them from storage and local cache.
It then removes unused update items and installs required items, once per item ID and version.
If reading the item statuses fails, launcher logs the error and attempts to install all required items.

An installation failure marks every dependent instance as `eFailed` with the installation error. These instances
remain in the local cache for status reporting, but are not prepared, persisted, or started. Other items can still
start normally. On a subsequent request, cached `eFailed` instances are prepared again after successful installation.
This retry applies to all failed instances, including failures during preparation or runtime startup.

After preparing eligible instances, launcher starts their networks and runtimes and sets the node instances statuses
in the status handler. The statuses changed by the launch, such as the failures to install, prepare or start the
instances, are set this way.

```mermaid
sequenceDiagram
    participant smclient
    participant statushandler
    participant launcher
    participant imagemanager
    participant runtimes@{ "type" : "collections" }
    participant storage

    smclient ->> launcher: RunInstances
    alt Previous launch is in progress
        launcher ->> smclient: eWrongState
    else Previous launch completed
        launcher ->> statushandler: SetNodeInstancesStatuses(nodeID, statuses)
        launcher ->> smclient: initial instances statuses
        loop Stop instances
            launcher ->> runtimes: StopInstance
            launcher ->> launcher: Stop instance network
            launcher ->> storage: RemoveInstanceInfo (ignore eNotFound)
            launcher ->> launcher: Release network and remove from cache
        end

        launcher ->> imagemanager: Remove unused update items
        launcher ->> imagemanager: GetItemsStatuses
        loop Required items not known to be installed
            launcher ->> imagemanager: InstallItem
            imagemanager -->> launcher: Installation result
        end

        loop Start instances
            launcher ->> launcher: Find or add to cache
            alt Item installation failed
                launcher ->> launcher: Set eFailed with installation error
            else Item available
                opt New or previously failed instance
                    launcher ->> storage: UpdateInstanceInfo
                    launcher ->> launcher: Prepare configs and network
                end
                alt Preparation succeeded
                    launcher ->> launcher: Start instance network
                    opt Network startup succeeded
                        launcher ->> runtimes: StartInstance
                        runtimes -->> launcher: status
                    end
                else Preparation failed
                    launcher ->> launcher: Set eFailed
                end
            end
        end
        launcher ->> statushandler: SetNodeInstancesStatuses(nodeID, statuses)
    end
```

Launcher processes instances in parallel using a thread pool. Installation, preparation, network startup, and
runtime startup are separate stages; each stage completes before the next one starts.

## Integrity recovery

Launcher recovers the update items whose content is broken by installing them again with
`ImageManagerItf::InstallItem`, which validates the item and downloads only the broken blobs. An item is recovered at
most once per request:

* after the instances of a request are prepared, launcher installs again once each item that has an instance whose
  item configs failed to read with `eIntegrity`. Then it prepares again the failed instances of the recovered items;
* after the instances of a request are started, launcher installs again once each item that has an instance failed to
  start with `eIntegrity`, unless the item was already recovered at the prepare stage. Then it starts again the failed
  instances of the recovered items.

An instance whose prepare or start fails with `eIntegrity` keeps its state until its item is recovered, so it isn't
reported as failed while it is being recovered. It fails only if the recovery doesn't help: the instances of an item
which can't be recovered fail with the recovery error, and an instance which fails the second prepare or start, or whose
item was already recovered at the prepare stage, fails with `eIntegrity`.

On module start, the stored instances are recovered the same way after they are started. The recovery downloads the
blobs from the CM, which connects only after the SM gets the instances statuses, so while the module start recovery is
in progress the instances statuses are provided without waiting for the launch, and the first request waits for the
recovery to finish instead of failing with `eWrongState`. The node instances statuses are set after the module start
recovery as they are changed by it.

Any other error doesn't trigger the recovery. The new or failed instances of an item whose installation failed aren't
started, so they aren't recovered either: they stay failed with the installation error until the next request. A
running instance of such an item keeps running.

## aos::sm::launcher::InstanceStatusReceiverItf

### OnInstancesStatusesReceived

Receives instances statuses from the runtimes and sets each of them in the status handler with
`SetInstanceStatus`.

### RebootRequired

Marks runtime for reboot. Reboot will be performed after current launch is completed.

## aos::sm::launcher::LauncherItf

Implements main launcher functionality to start and stop node instances.

### RunInstances

Runs the desired set of node instances, sets the initial node instances statuses in the status handler and returns
them.

## aos::sm::launcher::RebooterItf

### Reboot

Reboots the system.

## aos::sm::launcher::UpdateCheckerItf

### Check

Checks if update succeeded.
