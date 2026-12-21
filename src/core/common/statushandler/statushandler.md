# Status handler

Tracks the runtime status of deployable instances of the whole unit and notifies subscribers about status changes. It
is the common base for the CM status handler (`aos::cm::statushandler::StatusHandler`) and the SM status handler
(`aos::sm::statushandler::StatusHandler`). Both of them keep a replica of the instances statuses of the whole unit: the
storage and its update rules are the same, the specializations only define where the changes are sent.

It implements the following interfaces:

* [aos::statushandler::ProviderItf](itf/statushandler.hpp) - provides instances statuses to other modules and manages
  status listeners;
* [aos::statushandler::HandlerItf](itf/statushandler.hpp) - receives instances statuses from other modules.

It notifies subscribers through the following interface:

* [aos::statushandler::ListenerItf](itf/statushandler.hpp) - receives instance status change notifications.

```mermaid
classDiagram
    direction LR

    class StatusHandler ["aos::statushandler::StatusHandler"] {
    }

    class ProviderItf ["aos::statushandler::ProviderItf"] {
        <<interface>>
        GetAllInstancesStatuses(out:statuses)
        SubscribeListener(listener)
        UnsubscribeListener(listener)
    }

    class HandlerItf ["aos::statushandler::HandlerItf"] {
        <<interface>>
        SetNodeInstancesStatuses(nodeID, statuses)
        SetInstanceStatus(status)
    }

    class ListenerItf ["aos::statushandler::ListenerItf"] {
        <<interface>>
        OnInstanceStatusChanged(status)
    }

    StatusHandler ..|> ProviderItf
    StatusHandler ..|> HandlerItf
    StatusHandler ..> ListenerItf
```

## Storage

All statuses are stored in one array. The statuses with the same node ID form the list of this node, and the statuses
with an empty node ID form the list of unassigned instances: instances that don't belong to any node.

An instance status is identified by the instance ident **and** the node ID. The same instance may be present in two
lists for a short time, e.g. when it is moved to another node. Both statuses are stored, as the status that is not
visible now may become visible later.

The storage fits `cMaxNumInstances * 2` statuses, as an instance may be present in two lists when it is moved.

### Visible status

If an instance is present in several lists, only one of its statuses is visible. It is selected by the following rules:

1. a status with a node ID wins over a status of an unassigned instance;
2. a status in the `eActive` state wins over a status in any other state;
3. otherwise, the status that is already visible is kept.

`GetAllInstancesStatuses` returns only visible statuses, i.e. one status per instance.

### Listeners

Listeners are notified when the visible status of an instance is added or changed, including the case when another
status of the instance becomes visible. For the error field, the error value, code and message are compared, but not
the file name and line number. Listeners are not notified when an instance is removed from all lists.

The storage is not locked when listeners are called, so a listener can get the statuses. The updates are serialized
with the notifications, so a listener must not set statuses, subscribe or unsubscribe listeners: it should only
remember that the statuses are changed and process the change in its own thread.

## API

### SetNodeInstancesStatuses

Replaces the whole list of the node. This is the only way to add or remove instances of the node. The list may be
empty. An empty node ID means the list of unassigned instances.

All statuses in the list must have the same node ID as the `nodeID` parameter, otherwise `eInvalidArgument` is
returned. If the new list doesn't fit into the storage, `eNoMemory` is returned. In both cases the storage is not
changed.

### SetInstanceStatus

Updates the status of an instance that is already in the list of the status node. If there is no such instance, the
status is ignored, so a late status of a removed instance doesn't add this instance back.

### GetAllInstancesStatuses

Returns the visible statuses of all instances.

## Extension points

Derived status handlers override `SetNodeInstancesStatuses` and `SetInstanceStatus` to send the changes to other
nodes. The following protected helpers are provided for them:

* `Update` - runs an update with the storage locked, serializes the updates and notifies listeners about the changed
  visible statuses after the storage is unlocked. Derived handlers send the changes from the update, so the messages
  are sent in the order of the changes;
* `ReplaceStatuses`, `UpdateStatus` and `RemoveStatuses` - change the storage, called from the update only.
  `UpdateStatus` reports whether the stored status has changed, which allows sending only changed statuses;
* `GetNodeStatuses` and `GetNodeIDs` - return the stored lists, used to send the full lists on connect.

```mermaid
sequenceDiagram
    participant module
    participant statushandler
    participant listener

    module ->> statushandler: SetNodeInstancesStatuses(nodeID, statuses)

    statushandler ->> statushandler: lock storage
    statushandler ->> statushandler: replace node list
    statushandler ->> statushandler: select visible statuses of changed instances
    statushandler ->> statushandler: unlock storage

    loop for each changed visible status
        statushandler ->> listener: OnInstanceStatusChanged(status)
    end
```
