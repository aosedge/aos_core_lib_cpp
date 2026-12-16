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
* [aos::statushandler::HandlerItf](../../common/statushandler/itf/handler.hpp) - sets node and updated instances
  statuses;
* [aos::statushandler::ProviderItf](../../common/statushandler/itf/provider.hpp) - provides the statuses of the
  instances of all nodes and notifies their changes to start the instances waiting for dependencies;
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

    class StatusHandlerItf ["aos::statushandler::HandlerItf"] {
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
    Launcher ..> StatusHandlerItf
    Launcher ..> StorageItf
```

## Initialization

On SM start, launcher gets items that should be started on this node from the storage, checks current item status and
starts or stops corresponding item depends on its status. After all items updated, it sets node instances statuses to
the status handler.

```mermaid
sequenceDiagram
    participant statushandler
    participant launcher
    participant runtimes@{ "type" : "collections" }
    participant storage

    launcher ->> storage: GetAllInstancesInfos
    storage -->> launcher: instances

    loop instances
        launcher -->> launcher: addToCache

        launcher ->> runtimes: StartInstance
        runtimes -->> launcher: eActive
    end

    launcher ->> statushandler: SetNodeInstancesStatuses
```

Launcher processes instances in parallel using a thread pool.

## Run instances

The run instances request carries the full desired set of node instances. Launcher checks if previous launch is still
in progress. If so, it returns `eWrongState` error. Otherwise, it accepts the request and returns the initial node
instances statuses synchronously:

* an instance that is kept unchanged has its current status;
* a new instance or an instance with modified parameters has the `eActivating` state;
* a persistent instance that isn't in the desired set is kept with its current status;
* an instance that is stopped isn't included.

Then launcher processes the request asynchronously. It stops the node instances that aren't in the desired set, except
the persistent ones, and the instances with modified parameters, and removes them from storage and local cache. The
priority isn't used by SM, so an instance whose priority only is changed isn't restarted.
It then removes unused update items and installs required items, once per item ID and version.
If reading the item statuses fails, launcher logs the error and attempts to install all required items.

An installation failure marks every dependent instance as `eFailed` with the installation error. These instances
remain in the local cache for status reporting, but are not prepared, persisted, or started. Other items can still
start normally. On a subsequent request, cached `eFailed` instances are prepared again after successful installation.
This retry applies to all failed instances, including failures during preparation or runtime startup.

After preparing eligible instances, launcher starts their networks and runtimes and sends node instances statuses.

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
        launcher ->> statushandler: SetNodeInstancesStatuses
    end
```

Launcher processes instances in parallel using a thread pool. Installation, preparation, network startup, and
runtime startup are separate stages; each stage completes before the next one starts.

## Runtime dependencies

An item may declare runtime dependencies on other items in its item config. When the configs of a service instance
are loaded on prepare or on start, launcher records whether the instance has dependencies. Before the instance with
dependencies is started, launcher checks them against the statuses of the instances of all nodes got from
`aos::statushandler::ProviderItf::GetAllInstancesStatuses`. A dependency is satisfied if an instance of the dependency
item, of the type and ID given by the dependency `identifier`, with a version matching the `versions` range is active:

* the `started` and `healthy` conditions are satisfied by the active instance, as instances don't report health
  checks yet;
* the `completed` condition isn't supported yet: the instance gets the `eFailed` state with the `eNotSupported` error.

The instance with unsatisfied dependencies gets the `eDependency` state and isn't started. The checks are serialized,
so only one statuses buffer is allocated at once.

Launcher subscribes to the status handler. On each instance status change, the dependency thread waits until no
launch is in progress, checks the dependencies of the instances in the `eDependency` state and starts the instances
which dependencies are satisfied in parallel by the launch thread pool. Then it sets the node instances statuses and
restarts the offline TTL timer for the started instances. The run instances request received meanwhile is answered
with the initial statuses at once, so the CM doesn't time out, and its launch waits until the dependent instances are
started. The offline TTL handler triggered meanwhile waits for them as well. The status handler notifies the changes
under the launcher lock, so the listener only wakes up the dependency thread.

An instance whose dependency stops later keeps running: the dependencies of the instance which is active before a run
instances request aren't checked again by it. The instance in the `eDependency` state is checked again when it is in the
next run instances request.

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
recovery to finish instead of failing with `eWrongState`. The node instances statuses are set to the status handler
when the module start recovery begins, and again after it as they are changed by it.

Any other error doesn't trigger the recovery. The new or failed instances of an item whose installation failed aren't
started, so they aren't recovered either: they stay failed with the installation error until the next request. A
running instance of such an item keeps running.

## aos::sm::launcher::InstanceStatusReceiverItf

### OnInstancesStatusesReceived

Receive instances statuses. The reported state is kept in the instance data, so the node instances statuses set later
don't overwrite it. Except on module start, the statuses are set to the status handler as well.

### RebootRequired

Marks runtime for reboot. Reboot will be performed after current launch is completed.

## aos::statushandler::HandlerItf

### SetNodeInstancesStatuses

Sets node instances statuses once update is completed.

### SetInstanceStatus

Sets updated instance status received from runtimes.

## aos::statushandler::ListenerItf

### OnInstanceStatusChanged

Wakes up the dependency thread to start the instances waiting for dependencies.

## aos::sm::launcher::LauncherItf

Implements main launcher functionality to start and stop node instances.

### RunInstances

Runs the desired set of node instances and returns the initial node instances statuses.

## aos::sm::launcher::RebooterItf

### Reboot

Reboots the system.

## aos::sm::launcher::UpdateCheckerItf

### Check

Checks if update succeeded.
