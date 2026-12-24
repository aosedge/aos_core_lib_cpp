# SM client

Manages communication with CM.

It implements the following interfaces:

* [aos::alerts::SenderItf](../../common/alerts/itf/sender.hpp) - sends alerts to CM;
* [aos::monitoring::SenderItf](../../common/monitoring/itf/sender.hpp) - sends monitoring to CM;
* [aos::logging::SenderItf](../../common/logging/itf/sender.hpp) - sends system and instances logs to CM;
* [aos::sm::statushandler::SenderItf](../statushandler/itf/sender.hpp) - sends instances statuses to CM;
* [aos::common::imagemanager::BlobInfoProviderItf](../../common/imagemanager/itf/blobinfoprovider.hpp) - provides
  blobs info;
* [aos::cloudconnection::CloudConnectionItf](../../common/cloudconnection/itf/cloudconnection.hpp) - provides cloud
  connection status.

It uses the following interfaces:

* [aos::sm::launcher::RuntimeInfoProviderItf](../launcher/itf/runtimeinfoprovider.hpp) - provides runtimes info;
* [aos::sm::resourcemanager::ResourceInfoProviderItf](../resourcemanager/itf/resourceinfoprovider.hpp) - provides
resources info;
* [aos::sm::nodeconfig::NodeConfigHandlerItf](../nodeconfig/itf/nodeconfighandler.hpp) - updates node config;
* [aos::sm::launcher::LauncherItf](../launcher/itf/launcher.hpp) - starts/stops update item instances;
* [aos::sm::logging::LogProviderItf](../logging/itf/logprovider.hpp) - provides systemd and instances logs;
* [aos::sm::networkmanager::NetworkManagerItf](../networkmanager/itf/networkmanager.hpp) - setups network;
* [aos::monitoring::MonitoringItf](../../common/monitoring/itf/monitoring.hpp) - provides average monitoring data.

```mermaid
classDiagram
    direction LR

    class SMClientItf ["aos::sm:SMClientItf"] {
    }

    class AlertsSenderItf ["aos::alerts::SenderItf"] {
        <<interface>>
    }

    class MonitoringSenderItf ["aos::monitoring::SenderItf"] {
        <<interface>>
    }

    class LoggingSenderItf ["aos::logging::SenderItf"] {
        <<interface>>
    }

    class StatusSenderItf ["aos::sm::statushandler::SenderItf"] {
        <<interface>>
    }

    class BlobInfoProviderI ["aos::common::imagemanager::BlobInfoProviderItf"] {
        <<interface>>
    }

    class CloudConnectionItf ["aos::cloudconnection::CloudConnectionItf"] {
        <<interface>>
    }

    class RuntimeInfoProviderItf ["aos::sm::launcher::RuntimeInfoProviderItf"] {
        <<interface>>
    }

    class ResourceInfoProviderItf ["aos::sm::resourcemanager::ResourceInfoProviderItf"] {
        <<interface>>
    }

    class NodeConfigHandlerItf ["aos::sm::nodeconfig::NodeConfigHandlerItf"] {
        <<interface>>
    }

    class LauncherItf ["aos::sm::launcher::LauncherItf"] {
        <<interface>>
    }

    class LogProviderItf ["aos::sm::logging::LogProviderItf"] {
        <<interface>>
    }

    class NetworkManagerItf ["aos::sm::networkmanager::NetworkManagerItf"] {
        <<interface>>
    }

    class MonitoringItf ["aos::monitoring::MonitoringItf"] {
        <<interface>>
    }

    SMClientItf ..|> AlertsSenderItf
    SMClientItf ..|> MonitoringSenderItf
    SMClientItf ..|> LoggingSenderItf
    SMClientItf ..|> StatusSenderItf
    SMClientItf ..|> BlobInfoProviderItf
    SMClientItf ..|> CloudConnectionItf

    SMClientItf ..> RuntimeInfoProviderItf
    SMClientItf ..> ResourceInfoProviderItf
    SMClientItf ..> NodeConfigHandlerItf
    SMClientItf ..> LauncherItf
    SMClientItf ..> LogProviderItf
    SMClientItf ..> NetworkManagerItf
    SMClientItf ..> MonitoringItf
```
