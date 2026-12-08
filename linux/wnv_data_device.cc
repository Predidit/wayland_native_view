// wl_data_device_manager: clipboard (selection) between the nested clients.
// Drag and drop is not supported; drags are cancelled immediately.

#include <unistd.h>

#include <algorithm>

#include "wnv_internal.h"

namespace wnv {

namespace {

// ---------------------------------------------------------------------------
// wl_data_offer
// ---------------------------------------------------------------------------

DataOffer* OfferFromResource(wl_resource* r) {
  return static_cast<DataOffer*>(wl_resource_get_user_data(r));
}

void OfferAccept(wl_client*, wl_resource*, uint32_t, const char*) {}

void OfferReceive(wl_client*, wl_resource* r, const char* mime_type, int32_t fd) {
  DataOffer* offer = OfferFromResource(r);
  if (offer != nullptr && offer->source != nullptr && mime_type != nullptr) {
    wl_data_source_send_send(offer->source->resource, mime_type, fd);
  }
  close(fd);
}

void OfferDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }
void OfferFinish(wl_client*, wl_resource*) {}
void OfferSetActions(wl_client*, wl_resource*, uint32_t, uint32_t) {}

const struct wl_data_offer_interface kOfferImpl = {
    OfferAccept, OfferReceive, OfferDestroy, OfferFinish, OfferSetActions,
};

void OfferResourceDestroyed(wl_resource* r) {
  DataOffer* offer = OfferFromResource(r);
  if (offer == nullptr) return;
  auto& offers = offer->comp->offers;
  offers.erase(std::remove(offers.begin(), offers.end(), offer), offers.end());
  delete offer;
}

// ---------------------------------------------------------------------------
// wl_data_source
// ---------------------------------------------------------------------------

DataSource* SourceFromResource(wl_resource* r) {
  return static_cast<DataSource*>(wl_resource_get_user_data(r));
}

void SourceOffer(wl_client*, wl_resource* r, const char* mime_type) {
  DataSource* src = SourceFromResource(r);
  if (src != nullptr && mime_type != nullptr) src->mime_types.emplace_back(mime_type);
}

void SourceDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void SourceSetActions(wl_client*, wl_resource* r, uint32_t actions) {
  DataSource* src = SourceFromResource(r);
  if (src != nullptr) src->actions = actions;
}

const struct wl_data_source_interface kSourceImpl = {
    SourceOffer,
    SourceDestroy,
    SourceSetActions,
};

void SourceResourceDestroyed(wl_resource* r) {
  DataSource* src = SourceFromResource(r);
  if (src == nullptr) return;
  src->comp->DataSourceDestroyed(src);
  delete src;
}

// ---------------------------------------------------------------------------
// wl_data_device
// ---------------------------------------------------------------------------

void DeviceStartDrag(wl_client*, wl_resource*, wl_resource* source_res,
                     wl_resource*, wl_resource*, uint32_t) {
  if (source_res != nullptr) wl_data_source_send_cancelled(source_res);
}

void DeviceSetSelection(wl_client*, wl_resource* r, wl_resource* source_res,
                        uint32_t) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  comp->SetSelection(source_res ? SourceFromResource(source_res) : nullptr);
}

void DeviceRelease(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

const struct wl_data_device_interface kDeviceImpl = {
    DeviceStartDrag,
    DeviceSetSelection,
    DeviceRelease,
};

void DeviceResourceDestroyed(wl_resource* r) {
  wl_list_remove(wl_resource_get_link(r));
}

// ---------------------------------------------------------------------------
// wl_data_device_manager
// ---------------------------------------------------------------------------

void ManagerCreateDataSource(wl_client* client, wl_resource* r, uint32_t id) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  wl_resource* res = wl_resource_create(client, &wl_data_source_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  auto* src = new DataSource();
  src->comp = comp;
  src->resource = res;
  wl_resource_set_implementation(res, &kSourceImpl, src, SourceResourceDestroyed);
}

void ManagerGetDataDevice(wl_client* client, wl_resource* r, uint32_t id,
                          wl_resource*) {
  auto* comp = static_cast<CompositorImpl*>(wl_resource_get_user_data(r));
  wl_resource* res = wl_resource_create(client, &wl_data_device_interface,
                                        wl_resource_get_version(r), id);
  if (res == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(res, &kDeviceImpl, comp, DeviceResourceDestroyed);
  wl_list_insert(&comp->data_device_resources, wl_resource_get_link(res));
  if (comp->keyboard_focus != nullptr && comp->keyboard_focus->client == client) {
    comp->SendSelection(client);
  }
}

const struct wl_data_device_manager_interface kManagerImpl = {
    ManagerCreateDataSource,
    ManagerGetDataDevice,
};

void ManagerBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
  wl_resource* r = wl_resource_create(
      client, &wl_data_device_manager_interface,
      static_cast<int>(std::min<uint32_t>(version, kDataDeviceManagerVersion)), id);
  if (r == nullptr) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(r, &kManagerImpl, data, nullptr);
}

}  // namespace

bool CompositorImpl::InitDataDevice() {
  data_device_manager_global =
      wl_global_create(display, &wl_data_device_manager_interface,
                       kDataDeviceManagerVersion, this, ManagerBind);
  return data_device_manager_global != nullptr;
}

void CompositorImpl::SetSelection(DataSource* src) {
  if (selection == src) return;
  if (selection != nullptr) {
    wl_data_source_send_cancelled(selection->resource);
    for (DataOffer* offer : offers) {
      if (offer->source == selection) offer->source = nullptr;
    }
  }
  selection = src;
  if (keyboard_focus != nullptr) SendSelection(keyboard_focus->client);
  wl_display_flush_clients(display);
}

void CompositorImpl::SendSelection(wl_client* client) {
  wl_resource* dev;
  wl_resource_for_each(dev, &data_device_resources) {
    if (wl_resource_get_client(dev) != client) continue;
    if (selection == nullptr) {
      wl_data_device_send_selection(dev, nullptr);
      continue;
    }
    wl_resource* res = wl_resource_create(client, &wl_data_offer_interface,
                                          wl_resource_get_version(dev), 0);
    if (res == nullptr) continue;
    auto* offer = new DataOffer();
    offer->comp = this;
    offer->resource = res;
    offer->source = selection;
    offers.push_back(offer);
    wl_resource_set_implementation(res, &kOfferImpl, offer, OfferResourceDestroyed);
    wl_data_device_send_data_offer(dev, res);
    for (const std::string& mime : selection->mime_types) {
      wl_data_offer_send_offer(res, mime.c_str());
    }
    wl_data_device_send_selection(dev, res);
  }
}

void CompositorImpl::DataSourceDestroyed(DataSource* src) {
  for (DataOffer* offer : offers) {
    if (offer->source == src) offer->source = nullptr;
  }
  if (selection == src) {
    selection = nullptr;
    if (keyboard_focus != nullptr && !destroying) SendSelection(keyboard_focus->client);
  }
}

}  // namespace wnv
