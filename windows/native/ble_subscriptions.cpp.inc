// Adapted from the pinned universal_ble Windows subscription callback.
// Windows raises it on a worker, but the client objects also belong to
// Flutter's apartment, which reads them for every notification. Reading the
// list drops the clients that left, and that release waits for the UI thread:
// holding peripheral_mutex_ meanwhile froze the application for good when the
// UI thread wanted the same lock. Reconcile on the UI thread instead, in the
// same queue as the writes that follow a subscription.
fire_and_forget UniversalBlePlugin::PeripheralSubscribedClientsChanged(
    GattLocalCharacteristic const &local_char, IInspectable const &) {
  const auto callback = callback_operations_.TryAcquire();
  if (!callback.has_value())
    co_return;
  ui_thread_handler_.Post([this, callback, characteristic = local_char] {
    try {
      const auto characteristic_id = guid_to_uuid(characteristic.Uuid());
      const IVectorView<GattSubscribedClient> current_clients =
          characteristic.SubscribedClients();
      IVectorView<GattSubscribedClient> old_clients = nullptr;
      {
        std::lock_guard<std::mutex> lock(peripheral_mutex_);
        auto *characteristic_object =
            FindPeripheralGattCharacteristicObject(characteristic_id);
        if (characteristic_object == nullptr) {
          return;
        }
        old_clients = characteristic_object->stored_clients;
        characteristic_object->stored_clients = current_clients;
      }

      const auto contains = [](const auto &clients, const auto &client) {
        for (uint32_t i = 0; i < clients.Size(); ++i) {
          if (clients.GetAt(i) == client)
            return true;
        }
        return false;
      };
      for (uint32_t i = 0; i < current_clients.Size(); ++i) {
        const auto client = current_clients.GetAt(i);
        if (contains(old_clients, client))
          continue;
        const auto device_id =
            ParsePeripheralBluetoothClientId(client.Session().DeviceId().Id());
        // NoNetChat never uses the OS client name. An optional Windows device
        // information query can remain pending while valid GATT writes arrive;
        // publish subscription readiness immediately, under the existing lease.
        peripheral_callback_channel_->OnCharacteristicSubscriptionChange(
            device_id, characteristic_id, true, nullptr, SuccessCallback,
            ErrorCallback);
        const int64_t mtu = client.Session().MaxPduSize();
        peripheral_callback_channel_->OnMtuChange(device_id, mtu,
                                                  SuccessCallback,
                                                  ErrorCallback);
      }
      for (uint32_t i = 0; i < old_clients.Size(); ++i) {
        const auto client = old_clients.GetAt(i);
        if (contains(current_clients, client))
          continue;
        const auto device_id =
            ParsePeripheralBluetoothClientId(client.Session().DeviceId().Id());
        peripheral_callback_channel_->OnCharacteristicSubscriptionChange(
            device_id, characteristic_id, false, nullptr, SuccessCallback,
            ErrorCallback);
      }
    } catch (...) {
      // An unreadable list keeps the known clients for the next event.
      log_and_swallow_unknown("Peripheral subscribed clients");
    }
  });
}
