#include <fcntl.h>
#include <glib-unix.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

#include "wnv_internal.h"

namespace wnv {

namespace {

// A client that never writes or closes its end must not keep a read pending forever.
constexpr guint kSelectionReadTimeoutMs = 5000;
// Larger selections are not copied.
constexpr size_t kSelectionReadLimit = 64u << 20;

DataOffer* OfferFromResource(wl_resource* r) {
  return static_cast<DataOffer*>(wl_resource_get_user_data(r));
}

void OfferAccept(wl_client*, wl_resource*, uint32_t, const char*) {}

void OfferReceive(wl_client*, wl_resource* r, const char* mime_type, int32_t fd) {
  DataOffer* offer = OfferFromResource(r);
  if (offer != nullptr && offer->source != nullptr && mime_type != nullptr &&
      offer->source->Offers(mime_type)) {
    if (offer->source->host()) {
      if (offer->source->host_send) {
        offer->source->host_send(mime_type, fd);  // takes the descriptor
        return;
      }
    } else {
      wl_data_source_send_send(offer->source->resource, mime_type, fd);
    }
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

DataSource* SourceFromResource(wl_resource* r) {
  return static_cast<DataSource*>(wl_resource_get_user_data(r));
}

void SourceOffer(wl_client*, wl_resource* r, const char* mime_type) {
  DataSource* src = SourceFromResource(r);
  if (src != nullptr && mime_type != nullptr) src->mime_types.emplace_back(mime_type);
}

void SourceDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

void SourceSetActions(wl_client*, wl_resource*, uint32_t) {}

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

// Drag-and-drop is unsupported; cancel rather than leaving the client waiting.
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

gboolean OnSelectionReadable(gint fd, GIOCondition condition, gpointer data) {
  auto* read = static_cast<SelectionRead*>(data);
  char buffer[16384];
  for (;;) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n > 0) {
      read->data.append(buffer, static_cast<size_t>(n));
      if (read->data.size() > kSelectionReadLimit) {
        read->io_watch = 0;
        read->comp->FinishSelectionRead(read, false);
        return G_SOURCE_REMOVE;
      }
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && errno == EAGAIN && !(condition & (G_IO_HUP | G_IO_ERR))) {
      return G_SOURCE_CONTINUE;
    }
    // End of data, or an error.
    read->io_watch = 0;
    read->comp->FinishSelectionRead(read, n == 0);
    return G_SOURCE_REMOVE;
  }
}

gboolean OnSelectionReadTimeout(gpointer data) {
  auto* read = static_cast<SelectionRead*>(data);
  read->timeout = 0;
  read->comp->FinishSelectionRead(read, false);
  return G_SOURCE_REMOVE;
}

}  // namespace

bool DataSource::Offers(const std::string& mime_type) const {
  return std::find(mime_types.begin(), mime_types.end(), mime_type) != mime_types.end();
}

bool CompositorImpl::InitDataDevice() {
  data_device_manager_global =
      wl_global_create(display, &wl_data_device_manager_interface,
                       kDataDeviceManagerVersion, this, ManagerBind);
  return data_device_manager_global != nullptr;
}

void CompositorImpl::SetSelection(DataSource* src) {
  if (selection == src) return;
  DataSource* old = selection;
  if (old != nullptr) {
    for (DataOffer* offer : offers) {
      if (offer->source == old) offer->source = nullptr;
    }
    if (old->host()) {
      delete old;
    } else {
      wl_data_source_send_cancelled(old->resource);
    }
  }
  selection = src;
  if (keyboard_focus != nullptr) SendSelection(keyboard_focus->client);
  wl_display_flush_clients(display);
  if ((src == nullptr || !src->host()) && callbacks.selection && !destroying) {
    callbacks.selection(src != nullptr ? src->mime_types : std::vector<std::string>());
  }
}

void CompositorImpl::SetHostSelection(const std::vector<std::string>& mime_types,
                                      SelectionSendCallback send) {
  if (mime_types.empty()) {
    if (selection != nullptr && selection->host()) SetSelection(nullptr);
    return;
  }
  auto* src = new DataSource();
  src->comp = this;
  src->mime_types = mime_types;
  src->host_send = std::move(send);
  SetSelection(src);
}

void CompositorImpl::ReadSelection(const std::string& mime_type, SelectionReadCallback done) {
  if (selection == nullptr || selection->host() || !selection->Offers(mime_type)) {
    // Answer asynchronously, like a successful read.
    auto* cb = new SelectionReadCallback(std::move(done));
    g_idle_add_full(
        G_PRIORITY_DEFAULT,
        [](gpointer data) -> gboolean {
          (*static_cast<SelectionReadCallback*>(data))(false, std::string());
          return G_SOURCE_REMOVE;
        },
        cb, [](gpointer data) { delete static_cast<SelectionReadCallback*>(data); });
    return;
  }
  int fds[2];
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
    WNV_WARN("selection pipe failed: %s", g_strerror(errno));
    done(false, std::string());
    return;
  }
  wl_data_source_send_send(selection->resource, mime_type.c_str(), fds[1]);
  close(fds[1]);
  wl_display_flush_clients(display);

  auto* read = new SelectionRead();
  read->comp = this;
  read->fd = fds[0];
  read->done = std::move(done);
  read->io_watch = g_unix_fd_add(fds[0], static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
                                 OnSelectionReadable, read);
  read->timeout = g_timeout_add(kSelectionReadTimeoutMs, OnSelectionReadTimeout, read);
  selection_reads.push_back(read);
}

void CompositorImpl::FinishSelectionRead(SelectionRead* read, bool ok) {
  if (read->io_watch != 0) g_source_remove(read->io_watch);
  if (read->timeout != 0) g_source_remove(read->timeout);
  read->io_watch = read->timeout = 0;
  if (read->fd >= 0) close(read->fd);
  read->fd = -1;
  selection_reads.erase(std::remove(selection_reads.begin(), selection_reads.end(), read),
                        selection_reads.end());
  SelectionReadCallback done = std::move(read->done);
  std::string data = std::move(read->data);
  delete read;
  if (done) done(ok, ok ? std::move(data) : std::string());
}

void CompositorImpl::DestroyDataDevice() {
  // Pending reads are dropped without calling back: the owner is going away.
  for (SelectionRead* read : selection_reads) {
    if (read->io_watch != 0) g_source_remove(read->io_watch);
    if (read->timeout != 0) g_source_remove(read->timeout);
    if (read->fd >= 0) close(read->fd);
    delete read;
  }
  selection_reads.clear();
  if (selection != nullptr && selection->host()) {
    for (DataOffer* offer : offers) {
      if (offer->source == selection) offer->source = nullptr;
    }
    delete selection;
  }
  selection = nullptr;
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
    if (destroying) return;
    if (keyboard_focus != nullptr) SendSelection(keyboard_focus->client);
    if (callbacks.selection) callbacks.selection(std::vector<std::string>());
  }
}

}  // namespace wnv
