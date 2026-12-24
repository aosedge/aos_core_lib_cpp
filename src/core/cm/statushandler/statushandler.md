# CM status handler

Keeps a replica of the instances statuses of the whole unit and distributes them across the unit. It receives the
statuses of each node from `smcontroller` and the statuses of unassigned instances from `launcher`, stores them in the
[common status handler](../../common/statushandler/statushandler.md) and sends each change to all active SM nodes
except the node it came from, so every node keeps the statuses of the whole unit.

It implements the following interfaces:

* [aos::statushandler::ProviderItf](../../common/statushandler/itf/statushandler.hpp) - provides instances statuses to
  other CM modules;
* [aos::statushandler::HandlerItf](../../common/statushandler/itf/statushandler.hpp) - receives node instances
  statuses from `smcontroller`;
* [aos::cm::statushandler::HandlerItf](itf/statushandler.hpp) - receives unassigned instances statuses from `launcher`;
* [aos::cm::nodeinfoprovider::NodeInfoListenerItf](../nodeinfoprovider/itf/nodeinfoprovider.hpp) - tracks active
  nodes.

It requires the following interfaces:

* [aos::cm::nodeinfoprovider::NodeInfoProviderItf](../nodeinfoprovider/itf/nodeinfoprovider.hpp) - subscribes to
  node info changes;
* [aos::cm::statushandler::SenderItf](itf/sender.hpp) - sends instances statuses to nodes.

```mermaid
classDiagram
    direction LR

    class StatusHandler ["aos::cm::statushandler::StatusHandler"] {
    }

    class CommonStatusHandler ["aos::statushandler::StatusHandler"] {
    }

    class HandlerItf ["aos::cm::statushandler::HandlerItf"] {
        <<interface>>
        SetUnassignedInstancesStatuses(statuses)
    }

    class NodeInfoListenerItf ["aos::cm::nodeinfoprovider::NodeInfoListenerItf"] {
        <<interface>>
    }

    class NodeInfoProviderItf ["aos::cm::nodeinfoprovider::NodeInfoProviderItf"] {
        <<interface>>
    }

    class SenderItf ["aos::cm::statushandler::SenderItf"] {
        <<interface>>
        SendInstanceStatus(targetNodeID, status)
        SendNodeInstancesStatuses(targetNodeID, nodeID, statuses)
    }

    StatusHandler --|> CommonStatusHandler
    StatusHandler ..|> HandlerItf
    StatusHandler ..|> NodeInfoListenerItf

    StatusHandler ..> NodeInfoProviderItf
    StatusHandler ..> SenderItf
```

`aos::cm::statushandler::HandlerItf` doesn't extend `aos::statushandler::HandlerItf`: `launcher` sets only the
statuses of unassigned instances, and a standalone interface avoids a second `HandlerItf` base in the status handler.

## Active nodes

The status handler keeps the list of active nodes, i.e. the nodes the statuses are sent to. A node is active when
`nodeinfoprovider` reports it as connected, it has the SM component and its state is not `unprovisioned`. The list is
updated in `OnNodeInfoChanged`:

| Node in the list | Node is active | Action                                                                          |
|------------------|----------------|---------------------------------------------------------------------------------|
| no               | yes            | Add the node, send it the lists of all other nodes and of unassigned instances  |
| yes              | no             | Remove the node and its statuses, send its empty list to all other active nodes |
| yes              | yes            | Nothing to do                                                                   |
| no               | no             | Nothing to do                                                                   |

The list of unassigned instances is sent to an activated node even if it is empty. If sending fails, the sender closes
the connection, and the lists are sent again when the node is activated after the reconnect.

The node list is removed only when an active node becomes inactive: on connect, the node instances statuses are received
before the node becomes active.

`Start` subscribes to node info changes, `Stop` unsubscribes and clears the list of active nodes. The status handler
doesn't get the current node states on start: it should be started before `smcontroller` accepts connections.

The allocator passed to `Init` must fit one `InstanceStatusArray`: the lists sent to an activated node are allocated
from it.

## Ordering

Each update of the storage and the messages it sends are done under the storage lock, which also guards the list of
active nodes. Therefore:

* all nodes receive the changes in the same order as they are stored;
* an activated node receives the full lists before any other change, and doesn't miss a change made at the same time.

`nodeinfoprovider` calls `OnNodeInfoChanged` with its lock held, so the full lists are sent under it. The status handler
never calls `nodeinfoprovider` from the notification. Sender methods only put the message into the node queue and never
block.

## API

### SetNodeInstancesStatuses

Replaces the list of the node and sends it with `SendNodeInstancesStatuses` to all active nodes except this node. The
list is always sent, even if it is empty or not changed. Sending errors are logged and not returned.

### SetUnassignedInstancesStatuses

Replaces the list of unassigned instances and sends it to all active nodes. All statuses must have an empty node ID.

### SetInstanceStatus

Updates the status of an instance that is already in the list of the status node and, if it has changed, sends it with
`SendInstanceStatus` to all active nodes except the status node. A status of an unknown instance is ignored and not
sent.

## Workflow

### SM connection

```mermaid
sequenceDiagram
    participant smcontroller
    participant nodeinfoprovider
    participant statushandler

    Note over smcontroller: SM connected, node instances statuses received

    smcontroller ->> statushandler: SetNodeInstancesStatuses(nodeID, statuses)
    statushandler ->> statushandler: update storage

    loop active nodes except nodeID
        statushandler ->> smcontroller: SendNodeInstancesStatuses(targetNodeID, nodeID, statuses)
    end

    Note over smcontroller: SM info received

    smcontroller ->> nodeinfoprovider: OnSMInfoReceived(info)
    nodeinfoprovider ->> statushandler: OnNodeInfoChanged(info: node is active)
    statushandler ->> statushandler: add nodeID to active nodes

    loop for each other node and unassigned instances
        statushandler ->> smcontroller: SendNodeInstancesStatuses(nodeID, otherNodeID, statuses)
    end
```

### SM disconnection

```mermaid
sequenceDiagram
    participant smcontroller
    participant nodeinfoprovider
    participant statushandler

    smcontroller ->> nodeinfoprovider: OnSMDisconnected(nodeID)
    nodeinfoprovider ->> statushandler: OnNodeInfoChanged(info: node is not active)
    statushandler ->> statushandler: remove nodeID from active nodes, remove node list

    loop active nodes
        statushandler ->> smcontroller: SendNodeInstancesStatuses(targetNodeID, nodeID, empty)
    end
```

### Instance status change

```mermaid
sequenceDiagram
    participant smcontroller
    participant statushandler

    smcontroller ->> statushandler: SetInstanceStatus(status)
    statushandler ->> statushandler: update storage

    alt status changed
        loop active nodes except status nodeID
            statushandler ->> smcontroller: SendInstanceStatus(targetNodeID, status)
        end
    end
```
