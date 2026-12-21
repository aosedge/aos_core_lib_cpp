# SM status handler

Keeps a replica of the instances statuses of the whole unit: the statuses of the current node instances are set by
`launcher`, the statuses of other nodes and of unassigned instances are received from CM. It stores them in the
[common status handler](../../common/statushandler/statushandler.md), so SM modules see the statuses of the whole unit,
and sends the changes of the current node to CM.

It implements the following interfaces:

* [aos::statushandler::ProviderItf](../../common/statushandler/itf/statushandler.hpp) - provides instances statuses to
  other SM modules;
* [aos::statushandler::HandlerItf](../../common/statushandler/itf/statushandler.hpp) - receives the statuses of the
  current node from `launcher`, and the statuses of other nodes and of unassigned instances from `smclient`;
* [aos::sm::smclient::ConnectListenerItf](../smclient/itf/connection.hpp) - gets notified about CM connection.

It requires the following interfaces:

* [aos::iamclient::CurrentNodeInfoProviderItf](../../common/iamclient/itf/currentnodeinfoprovider.hpp) - gets the
  current node ID;
* [aos::sm::smclient::ConnectionItf](../smclient/itf/connection.hpp) - subscribes to CM connection events;
* [aos::sm::statushandler::SenderItf](itf/sender.hpp) - sends instances statuses to CM.

```mermaid
classDiagram
    direction LR

    class StatusHandler ["aos::sm::statushandler::StatusHandler"] {
    }

    class CommonStatusHandler ["aos::statushandler::StatusHandler"] {
    }

    class ConnectListenerItf ["aos::sm::smclient::ConnectListenerItf"] {
        <<interface>>
    }

    class CurrentNodeInfoProviderItf ["aos::iamclient::CurrentNodeInfoProviderItf"] {
        <<interface>>
    }

    class ConnectionItf ["aos::sm::smclient::ConnectionItf"] {
        <<interface>>
    }

    class SenderItf ["aos::sm::statushandler::SenderItf"] {
        <<interface>>
        SendInstanceStatus(status)
        SendNodeInstancesStatuses(statuses)
    }

    StatusHandler --|> CommonStatusHandler
    StatusHandler ..|> ConnectListenerItf

    StatusHandler ..> CurrentNodeInfoProviderItf
    StatusHandler ..> ConnectionItf
    StatusHandler ..> SenderItf
```

## Sending rule

The only peer of SM is CM. SM sends only the changes of its own node, as all other changes came from CM. The current
node ID is taken from `CurrentNodeInfoProviderItf` on `Init`. The statuses are set with the same `HandlerItf` methods
by `launcher` and `smclient`, so they must have the node ID set:

* `launcher` sets the current node ID;
* `smclient` sets the node ID of the received message. The statuses inside `NodeInstancesStatus` don't have their own
  node ID, so the node ID of the list is set in each of them.

## CM connection

The statuses are sent to CM only after `OnConnect` is received from `smclient`. Before that, the statuses are only
stored. On `OnConnect`, the status handler:

1. removes the lists of other nodes and the list of unassigned instances. The nodes that were removed while SM was not
   connected would remain in the storage otherwise. CM sends the actual lists after the node becomes active;
2. sends the list of the current node with `SendNodeInstancesStatuses`.

`smclient` sends the SM info after `OnConnect`, so CM has the actual list of the node when the node becomes active.
`launcher` sets the list of the current node before `smclient` starts connecting to CM: otherwise, SM would send an
empty list, which means for CM that there are no instances on the node.

`ConnectListenerItf` doesn't notify about disconnection: once connected, the status handler always tries to send the
changes. The message queue of the connection is discarded when the connection is closed, and the full list is sent
again on the next connection. While SM is not connected to CM, it keeps the last known statuses of other nodes.

`Start` subscribes to the connection. `Stop` unsubscribes and stops sending statuses, even if unsubscribing fails.
`UnsubscribeListener` waits for the connect notification in progress, so `OnConnect` is never called after `Stop`
returns.

The allocator passed to `Init` must fit one `NodeInfo` or one `InstanceStatusArray`: the current node info on `Init`
and the list sent on connect are allocated from it.

## API

### SetNodeInstancesStatuses

Replaces the list of the node and, if the node is the current node and CM is connected, sends the list to CM. The list
is always sent, even if it is empty or not changed. Sending errors are logged and not returned.

### SetInstanceStatus

Updates the status of an instance that is already in the list of the status node and, if it has changed, belongs to the
current node and CM is connected, sends it to CM with `SendInstanceStatus`. A status of an unknown instance is ignored.

## Workflow

### Connection to CM

```mermaid
sequenceDiagram
    participant launcher
    participant statushandler
    participant smclient
    participant CM

    launcher ->> statushandler: SetNodeInstancesStatuses(nodeID, statuses)
    statushandler ->> statushandler: update storage, notify listeners

    Note over smclient: Connected to CM

    smclient ->> statushandler: OnConnect()
    statushandler ->> statushandler: remove other nodes and unassigned lists
    statushandler ->> smclient: SendNodeInstancesStatuses(statuses)
    smclient ->> CM: NodeInstancesStatus(nodeID, instances)
    smclient ->> CM: SMInfo(info)

    loop for each other node and unassigned instances
        CM ->> smclient: NodeInstancesStatus(otherNodeID, instances)
        smclient ->> statushandler: SetNodeInstancesStatuses(otherNodeID, statuses)
        statushandler ->> statushandler: update storage, notify listeners
    end
```

### Instance status change

```mermaid
sequenceDiagram
    participant launcher
    participant statushandler
    participant smclient

    launcher ->> statushandler: SetInstanceStatus(status)
    statushandler ->> statushandler: update storage, notify listeners

    alt status changed and CM connected
        statushandler ->> smclient: SendInstanceStatus(status)
    end

    Note over smclient: Instance status received from CM

    smclient ->> statushandler: SetInstanceStatus(status)
    statushandler ->> statushandler: update storage, notify listeners
```
