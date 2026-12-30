/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edasset
 */

#include <memory>

#include "AS_asset_library.hh"

#include "AS_asset_catalog.hh"

#include "BKE_main.hh"

#include "BLI_string_utils.hh"
#include "BLI_vector.hh"

#include "RNA_access.hh"

#include "ED_asset_catalog.hh"

#include "WM_api.hh"

namespace blender::ed::asset {

using namespace blender::asset_system;

static bool has_any_editable_nested_library()
{
  bool found = false;
  AssetLibrary::foreach_loaded(
      [&](AssetLibrary &nested) {
        if (!found && !nested.is_read_only() && !nested.catalog_service().is_read_only()) {
          found = true;
        }
      },
      /*include_all_library=*/false);
  return found;
}

static AssetLibrary *find_editable_owner_library_for_catalog(const CatalogID &catalog_id)
{
  AssetLibrary *owner = nullptr;
  AssetLibrary::foreach_loaded(
      [&](AssetLibrary &nested) {
        if (owner || nested.is_read_only() || nested.catalog_service().is_read_only()) {
          return;
        }
        if (nested.catalog_service().find_catalog(catalog_id) != nullptr) {
          owner = &nested;
        }
      },
      /*include_all_library=*/false);
  return owner;
}

static bool is_addon_library_path(StringRef root_path)
{
  std::string lower = root_path;
  for (char &ch : lower) {
    if (ch >= 'A' && ch <= 'Z') {
      ch = char(ch - 'A' + 'a');
    }
    if (ch == '\\') {
      ch = '/';
    }
  }
  return lower.find("/scripts/addons/") != std::string::npos ||
         lower.find("/extensions/") != std::string::npos;
}

static AssetLibrary *find_default_editable_library_for_new_catalog(StringRef parent_path)
{
  AssetLibrary *matched_parent = nullptr;
  AssetLibrary *preferred_custom = nullptr;
  AssetLibrary *any_custom = nullptr;
  AssetLibrary *local_lib = nullptr;

  const AssetCatalogPath parent_cat_path = parent_path.is_empty() ? AssetCatalogPath("") :
                                                                    AssetCatalogPath(parent_path);

  AssetLibrary::foreach_loaded(
      [&](AssetLibrary &nested) {
        if (nested.is_read_only() || nested.catalog_service().is_read_only()) {
          return;
        }
        if (!parent_path.is_empty() && !matched_parent &&
            nested.catalog_service().find_catalog_by_path(parent_cat_path) != nullptr)
        {
          matched_parent = &nested;
        }
        if (nested.library_type() == ASSET_LIBRARY_CUSTOM && !nested.root_path().is_empty()) {
          if (!any_custom) {
            any_custom = &nested;
          }
          if (!preferred_custom && !is_addon_library_path(nested.root_path())) {
            preferred_custom = &nested;
          }
        }
        else if (nested.library_type() == ASSET_LIBRARY_LOCAL && !local_lib) {
          local_lib = &nested;
        }
      },
      /*include_all_library=*/false);

  if (matched_parent) {
    return matched_parent;
  }
  if (preferred_custom) {
    return preferred_custom;
  }
  if (any_custom) {
    return any_custom;
  }
  return local_lib;
}

static void autosave_on_disk_library(AssetLibrary &library)
{
  if (!library.root_path().is_empty() && !library.catalog_service().is_read_only()) {
    library.catalog_service().write_to_disk("");
  }
}

static void rebuild_all_library_now()
{
  all_library_tag_catalogs_dirty();
  all_library_reload_catalogs_if_dirty();
}

static Vector<std::weak_ptr<AssetCatalogService>> g_all_catalog_undo_stack;
static Vector<std::weak_ptr<AssetCatalogService>> g_all_catalog_redo_stack;

static void record_all_library_catalog_edit(AssetLibrary &owner)
{
  g_all_catalog_undo_stack.append(owner.catalog_service_ptr());
  g_all_catalog_redo_stack.clear();
}

static AssetLibrary *find_loaded_library_for_service(const AssetCatalogService *service)
{
  if (!service) {
    return nullptr;
  }
  AssetLibrary *found = nullptr;
  AssetLibrary::foreach_loaded(
      [&](AssetLibrary &nested) {
        if (!found && &nested.catalog_service() == service) {
          found = &nested;
        }
      },
      /*include_all_library=*/false);
  return found;
}

bool catalogs_can_undo(const AssetLibrary &library)
{
  if (library.library_type() != ASSET_LIBRARY_ALL) {
    return library.catalog_service().is_undo_possbile();
  }
  for (int64_t i = g_all_catalog_undo_stack.size() - 1; i >= 0; i--) {
    if (std::shared_ptr<AssetCatalogService> svc = g_all_catalog_undo_stack[i].lock()) {
      AssetLibrary *owner = find_loaded_library_for_service(svc.get());
      if (owner && !owner->is_read_only() && !svc->is_read_only() && svc->is_undo_possbile()) {
        return true;
      }
    }
  }
  bool any_undo = false;
  AssetLibrary::foreach_loaded(
      [&](AssetLibrary &nested) {
        if (!any_undo && !nested.is_read_only() && !nested.catalog_service().is_read_only() &&
            nested.catalog_service().is_undo_possbile())
        {
          any_undo = true;
        }
      },
      /*include_all_library=*/false);
  return any_undo;
}

bool catalogs_can_redo(const AssetLibrary &library)
{
  if (library.library_type() != ASSET_LIBRARY_ALL) {
    return library.catalog_service().is_redo_possbile();
  }
  for (int64_t i = g_all_catalog_redo_stack.size() - 1; i >= 0; i--) {
    if (std::shared_ptr<AssetCatalogService> svc = g_all_catalog_redo_stack[i].lock()) {
      AssetLibrary *owner = find_loaded_library_for_service(svc.get());
      if (owner && !owner->is_read_only() && !svc->is_read_only() && svc->is_redo_possbile()) {
        return true;
      }
    }
  }
  bool any_redo = false;
  AssetLibrary::foreach_loaded(
      [&](AssetLibrary &nested) {
        if (!any_redo && !nested.is_read_only() && !nested.catalog_service().is_read_only() &&
            nested.catalog_service().is_redo_possbile())
        {
          any_redo = true;
        }
      },
      /*include_all_library=*/false);
  return any_redo;
}

bool catalogs_undo(AssetLibrary &library)
{
  if (library.library_type() != ASSET_LIBRARY_ALL) {
    AssetCatalogService &service = library.catalog_service();
    if (!service.is_undo_possbile()) {
      return false;
    }
    service.undo();
    if (!g_all_catalog_undo_stack.is_empty()) {
      if (std::shared_ptr<AssetCatalogService> top = g_all_catalog_undo_stack.last().lock();
          top.get() == &service)
      {
        g_all_catalog_undo_stack.pop_last();
        g_all_catalog_redo_stack.append(library.catalog_service_ptr());
      }
    }
    autosave_on_disk_library(library);
    all_library_tag_catalogs_dirty();
    return true;
  }

  AssetLibrary *target_lib = nullptr;
  while (!g_all_catalog_undo_stack.is_empty()) {
    std::weak_ptr<AssetCatalogService> weak_svc = g_all_catalog_undo_stack.pop_last();
    if (std::shared_ptr<AssetCatalogService> svc = weak_svc.lock()) {
      AssetLibrary *owner = find_loaded_library_for_service(svc.get());
      if (owner && !owner->is_read_only() && !svc->is_read_only() && svc->is_undo_possbile()) {
        target_lib = owner;
        break;
      }
    }
  }
  if (!target_lib) {
    AssetLibrary::foreach_loaded(
        [&](AssetLibrary &nested) {
          if (!target_lib && !nested.is_read_only() && !nested.catalog_service().is_read_only() &&
              nested.catalog_service().is_undo_possbile())
          {
            target_lib = &nested;
          }
        },
        /*include_all_library=*/false);
  }
  if (!target_lib) {
    return false;
  }

  target_lib->catalog_service().undo();
  g_all_catalog_redo_stack.append(target_lib->catalog_service_ptr());
  autosave_on_disk_library(*target_lib);
  rebuild_all_library_now();
  return true;
}

bool catalogs_redo(AssetLibrary &library)
{
  if (library.library_type() != ASSET_LIBRARY_ALL) {
    AssetCatalogService &service = library.catalog_service();
    if (!service.is_redo_possbile()) {
      return false;
    }
    service.redo();
    if (!g_all_catalog_redo_stack.is_empty()) {
      if (std::shared_ptr<AssetCatalogService> top = g_all_catalog_redo_stack.last().lock();
          top.get() == &service)
      {
        g_all_catalog_redo_stack.pop_last();
        g_all_catalog_undo_stack.append(library.catalog_service_ptr());
      }
    }
    autosave_on_disk_library(library);
    all_library_tag_catalogs_dirty();
    return true;
  }

  AssetLibrary *target_lib = nullptr;
  while (!g_all_catalog_redo_stack.is_empty()) {
    std::weak_ptr<AssetCatalogService> weak_svc = g_all_catalog_redo_stack.pop_last();
    if (std::shared_ptr<AssetCatalogService> svc = weak_svc.lock()) {
      AssetLibrary *owner = find_loaded_library_for_service(svc.get());
      if (owner && !owner->is_read_only() && !svc->is_read_only() && svc->is_redo_possbile()) {
        target_lib = owner;
        break;
      }
    }
  }
  if (!target_lib) {
    AssetLibrary::foreach_loaded(
        [&](AssetLibrary &nested) {
          if (!target_lib && !nested.is_read_only() && !nested.catalog_service().is_read_only() &&
              nested.catalog_service().is_redo_possbile())
          {
            target_lib = &nested;
          }
        },
        /*include_all_library=*/false);
  }
  if (!target_lib) {
    return false;
  }

  target_lib->catalog_service().redo();
  g_all_catalog_undo_stack.append(target_lib->catalog_service_ptr());
  autosave_on_disk_library(*target_lib);
  rebuild_all_library_now();
  return true;
}

bool catalogs_read_only(const AssetLibrary &library)
{
  if (library.library_type() == ASSET_LIBRARY_ALL) {
    return !has_any_editable_nested_library();
  }
  const asset_system::AssetCatalogService &catalog_service = library.catalog_service();
  return catalog_service.is_read_only();
}

bool catalog_id_is_editable(const AssetLibrary &library, const CatalogID &catalog_id)
{
  if (library.library_type() == ASSET_LIBRARY_ALL) {
    return find_editable_owner_library_for_catalog(catalog_id) != nullptr;
  }
  return !library.catalog_service().is_read_only();
}

static std::string catalog_name_ensure_unique(AssetCatalogService &catalog_service,
                                              StringRefNull name,
                                              StringRef parent_path)
{
  char unique_name[MAX_NAME] = "";
  BLI_uniquename_cb(
      [&](const StringRef check_name) {
        AssetCatalogPath fullpath = AssetCatalogPath(parent_path) / check_name;
        return catalog_service.find_catalog_by_path(fullpath);
      },
      name.c_str(),
      '.',
      unique_name,
      sizeof(unique_name));

  return unique_name;
}

asset_system::AssetCatalog *catalog_add(AssetLibrary *library,
                                        StringRefNull name,
                                        StringRef parent_path)
{
  if (!library) {
    return nullptr;
  }
  if (library->library_type() == ASSET_LIBRARY_ALL) {
    AssetLibrary *owner = find_default_editable_library_for_new_catalog(parent_path);
    if (!owner) {
      return nullptr;
    }
    asset_system::AssetCatalog *created = catalog_add(owner, name, parent_path);
    if (!created) {
      return nullptr;
    }
    const CatalogID created_id = created->catalog_id;
    rebuild_all_library_now();
    return library->catalog_service().find_catalog(created_id);
  }

  asset_system::AssetCatalogService &catalog_service = library->catalog_service();
  if (catalog_service.is_read_only()) {
    return nullptr;
  }

  std::string unique_name = catalog_name_ensure_unique(catalog_service, name, parent_path);
  AssetCatalogPath fullpath = AssetCatalogPath(parent_path) / unique_name;

  catalog_service.undo_push();
  asset_system::AssetCatalog *new_catalog = catalog_service.create_catalog(fullpath);
  if (!new_catalog) {
    return nullptr;
  }
  record_all_library_catalog_edit(*library);
  catalog_service.tag_has_unsaved_changes(new_catalog);
  const CatalogID created_id = new_catalog->catalog_id;
  autosave_on_disk_library(*library);

  WM_main_add_notifier(NC_SPACE | ND_SPACE_ASSET_PARAMS, nullptr);
  return catalog_service.find_catalog(created_id);
}

void catalog_remove(AssetLibrary *library, const CatalogID &catalog_id)
{
  if (!library) {
    return;
  }
  if (library->library_type() == ASSET_LIBRARY_ALL) {
    AssetLibrary *owner = find_editable_owner_library_for_catalog(catalog_id);
    if (!owner) {
      return;
    }
    catalog_remove(owner, catalog_id);
    rebuild_all_library_now();
    return;
  }

  asset_system::AssetCatalogService &catalog_service = library->catalog_service();
  if (catalog_service.is_read_only()) {
    return;
  }

  catalog_service.undo_push();
  record_all_library_catalog_edit(*library);
  catalog_service.tag_has_unsaved_changes(nullptr);
  catalog_service.prune_catalogs_by_id(catalog_id);
  autosave_on_disk_library(*library);
  WM_main_add_notifier(NC_SPACE | ND_SPACE_ASSET_PARAMS, nullptr);
}

void catalog_rename(AssetLibrary *library,
                    const CatalogID catalog_id,
                    const StringRefNull new_name)
{
  if (!library) {
    return;
  }
  if (library->library_type() == ASSET_LIBRARY_ALL) {
    AssetLibrary *owner = find_editable_owner_library_for_catalog(catalog_id);
    if (!owner) {
      return;
    }
    catalog_rename(owner, catalog_id, new_name);
    rebuild_all_library_now();
    return;
  }

  asset_system::AssetCatalogService &catalog_service = library->catalog_service();
  if (catalog_service.is_read_only()) {
    return;
  }

  AssetCatalog *catalog = catalog_service.find_catalog(catalog_id);
  if (!catalog) {
    return;
  }

  const AssetCatalogPath new_path = catalog->path.parent() / StringRef(new_name);
  const AssetCatalogPath clean_new_path = new_path.cleanup();

  if (new_path == catalog->path || clean_new_path == catalog->path) {
    /* Nothing changed, so don't bother renaming for nothing. */
    return;
  }

  catalog_service.undo_push();
  record_all_library_catalog_edit(*library);
  catalog_service.tag_has_unsaved_changes(catalog);
  catalog_service.update_catalog_path(catalog_id, clean_new_path);
  autosave_on_disk_library(*library);
  WM_main_add_notifier(NC_SPACE | ND_SPACE_ASSET_PARAMS, nullptr);
}

void catalog_move(AssetLibrary *library,
                  const CatalogID src_catalog_id,
                  const std::optional<CatalogID> dst_parent_catalog_id)
{
  if (!library) {
    return;
  }
  if (library->library_type() == ASSET_LIBRARY_ALL) {
    AssetLibrary *owner = find_editable_owner_library_for_catalog(src_catalog_id);
    if (!owner) {
      return;
    }
    AssetCatalogService &owner_service = owner->catalog_service();
    AssetCatalog *src_catalog = owner_service.find_catalog(src_catalog_id);
    if (!src_catalog) {
      return;
    }
    AssetCatalogPath dst_parent_path("");
    if (dst_parent_catalog_id) {
      const AssetCatalog *dst_in_all = library->catalog_service().find_catalog(
          *dst_parent_catalog_id);
      if (!dst_in_all) {
        return;
      }
      dst_parent_path = dst_in_all->path;
    }
    std::string unique_name = catalog_name_ensure_unique(
        owner_service, src_catalog->path.name(), dst_parent_path.c_str());
    const AssetCatalogPath new_path = dst_parent_catalog_id ? (dst_parent_path / unique_name) :
                                                              AssetCatalogPath{unique_name};
    const AssetCatalogPath clean_new_path = new_path.cleanup();
    if (new_path == src_catalog->path || clean_new_path == src_catalog->path) {
      return;
    }
    owner_service.undo_push();
    record_all_library_catalog_edit(*owner);
    owner_service.tag_has_unsaved_changes(src_catalog);
    owner_service.update_catalog_path(src_catalog_id, clean_new_path);
    autosave_on_disk_library(*owner);
    rebuild_all_library_now();
    WM_main_add_notifier(NC_SPACE | ND_SPACE_ASSET_PARAMS, nullptr);
    return;
  }

  asset_system::AssetCatalogService &catalog_service = library->catalog_service();
  if (catalog_service.is_read_only()) {
    return;
  }

  AssetCatalog *src_catalog = catalog_service.find_catalog(src_catalog_id);
  if (!src_catalog) {
    BLI_assert_unreachable();
    return;
  }
  AssetCatalog *dst_catalog = dst_parent_catalog_id ?
                                  catalog_service.find_catalog(*dst_parent_catalog_id) :
                                  nullptr;
  if (!dst_catalog && dst_parent_catalog_id) {
    BLI_assert_unreachable();
    return;
  }

  std::string unique_name = catalog_name_ensure_unique(
      catalog_service, src_catalog->path.name(), dst_catalog ? dst_catalog->path.c_str() : "");
  /* If a destination catalog was given, construct the path using that. Otherwise, the path is just
   * the name of the catalog to be moved, which means it ends up at the root level. */
  const AssetCatalogPath new_path = dst_catalog ? (dst_catalog->path / unique_name) :
                                                  AssetCatalogPath{unique_name};
  const AssetCatalogPath clean_new_path = new_path.cleanup();

  if (new_path == src_catalog->path || clean_new_path == src_catalog->path) {
    /* Nothing changed, so don't bother renaming for nothing. */
    return;
  }

  catalog_service.undo_push();
  record_all_library_catalog_edit(*library);
  catalog_service.tag_has_unsaved_changes(src_catalog);
  catalog_service.update_catalog_path(src_catalog_id, clean_new_path);
  autosave_on_disk_library(*library);
  WM_main_add_notifier(NC_SPACE | ND_SPACE_ASSET_PARAMS, nullptr);
}

void catalogs_save_from_main_path(AssetLibrary *library, const Main *bmain)
{
  if (!library) {
    return;
  }
  if (library->library_type() == ASSET_LIBRARY_ALL) {
    AssetLibrary::foreach_loaded(
        [&](AssetLibrary &nested) {
          if (nested.is_read_only() || nested.catalog_service().is_read_only()) {
            return;
          }
          if (!nested.catalog_service().has_unsaved_changes()) {
            return;
          }
          if (nested.root_path().is_empty() && (!bmain || !bmain->filepath[0])) {
            return;
          }
          nested.catalog_service().undo_push();
          nested.catalog_service().write_to_disk(bmain ? bmain->filepath : "");
        },
        /*include_all_library=*/false);
    rebuild_all_library_now();
    return;
  }

  asset_system::AssetCatalogService &catalog_service = library->catalog_service();
  if (catalog_service.is_read_only()) {
    return;
  }

  /* Since writing to disk also means loading any on-disk changes, it may be a good idea to store
   * an undo step. */
  catalog_service.undo_push();
  catalog_service.write_to_disk(bmain ? bmain->filepath : "");
}

void catalogs_save_from_asset_reference(AssetLibrary &library, const AssetWeakReference &reference)
{
  asset_system::AssetCatalogService &catalog_service = library.catalog_service();
  if (catalog_service.is_read_only()) {
    return;
  }

  char asset_full_path_buffer[1024 + MAX_ID_NAME /*FILE_MAX_LIBEXTRA*/];
  char *file_path = nullptr;
  AS_asset_full_path_explode_from_weak_ref(
      &reference, asset_full_path_buffer, &file_path, nullptr, nullptr);
  if (!file_path) {
    BLI_assert_unreachable();
    return;
  }

  /* Since writing to disk also means loading any on-disk changes, it may be a good idea to store
   * an undo step. */
  catalog_service.undo_push();
  catalog_service.write_to_disk(file_path);
}

void catalogs_set_save_catalogs_when_file_is_saved(const bool should_save)
{
  asset_system::AssetLibrary::save_catalogs_when_file_is_saved = should_save;
}

bool catalogs_get_save_catalogs_when_file_is_saved()
{
  return asset_system::AssetLibrary::save_catalogs_when_file_is_saved;
}

}  // namespace blender::ed::asset
