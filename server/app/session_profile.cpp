#include "app/session.hpp"
#include "app/session_profile.hpp"
#include "app/world_router.hpp"
#include "app/world_projection.hpp"
#include "core/hash.hpp"
#include "core/npc_rules.hpp"
#include "wire/combat_projection.hpp"
#include "wire/shop.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace florr::app {

namespace {
bool selectable_main_map(const WorldRouter* router, const world::WorldInstance* world,
                         std::string_view map) {
  return router ? router->maps().contains(std::string(map)) || router->find_world(map)
                : world && world->map().map_id() == map;
}

wire::Equipment stored_equipment(store::Guests& guests, const std::string& identity) {
  wire::Equipment equipment{};
  for (const auto& item : guests.equipment(identity)) {
    if (item.slot < equipment.size()) {
      equipment[item.slot] = {item.type, static_cast<std::uint8_t>(item.rarity)};
    }
  }
  return equipment;
}

void refresh_loadout(LogicalSession& state, store::Guests& guests) {
  state.last_equipment.erase(state.body);
  state.last_talents.erase(state.body);
  const auto persisted = stored_equipment(guests, state.identity);
  if (state.is_split()) {
    auto& primary = state.split_parts[0];
    primary.equipment = persisted;
    primary.talents = guests.talents(state.identity);
    state.last_equipment.erase(primary.body);
    state.last_talents.erase(primary.body);
    if (state.active_split_part == 0) {
      state.equipment = persisted;
    }
    if (state.world) {
      state.world->enqueue_loadout(state.account, world_loadout(persisted));
    }
    return;
  }
  state.equipment = persisted;
  state.deferred_equipment_resize =
      !guests.transient() &&
      guests.equipment_slots(state.identity) !=
          core::talent_effects(guests.talents(state.identity)).slots;
  if (state.world) {
    state.world->enqueue_loadout(state.account, world_loadout(state.equipment));
  }
}
}  // namespace

void enqueue_progression(const LogicalSession& state, store::Guests& guests) {
  if (guests.transient()) {
    state.world->set_rift_slots(state.account, guests.equipment_slots(state.identity));
    state.world->enqueue_level(state.account, 1);
    return;
  }
  state.world->enqueue_talents(state.account, guests.talents(state.identity));
  state.world->enqueue_level(state.account, guests.level(state.identity));
}

core::AccountId account_from_token(std::string_view token) {
  // Visitor tokens are opaque credentials; the account identity is a stable
  // non-reversible projection so the world never stores the credential itself.
  const auto digest = core::sha256_hex(token);
  std::uint64_t value{};
  for (std::size_t i = 0; i < 16; ++i) {
    const char digit = digest[i];
    value =
        (value << 4) | static_cast<std::uint64_t>(digit <= '9' ? digit - '0' : digit - 'a' + 10);
  }
  return core::AccountId(value == 0 ? 1 : value);
}

world::Loadout world_loadout(const wire::Equipment& equipment) {
  world::Loadout result{};
  for (std::size_t i = 0; i < equipment.size(); ++i) {
    if (!equipment[i].type) {
      continue;
    }
    const auto kind = world::petal_from_client(equipment[i].type);
    const auto rarity = world::rarity_from_client(equipment[i].rarity);
    if (!kind || !rarity) {
      throw std::runtime_error("Unknown equipped item");
    }
    result[i] = {*kind, *rarity};
  }
  return result;
}

struct CachedProfile {
  std::string identity;
  std::uint64_t version{};
  wire::GuestProfile profile;
  std::vector<std::string> visited;
};

namespace {
wire::GuestProfile load_profile(store::Guests& guests, const LogicalSession& state,
                                const world::WorldCatalog& catalog, double now) {
  wire::GuestProfile result;
  // The native Passkey flow uses this public account ID as its credential user.id.
  // Keep the secret guest/session bearer in command identity only.
  result.token = store::public_account_id(state.identity);
  result.has_passkey = guests.has_passkey(state.identity);
  result.experience = guests.transient() ? 0 : guests.experience(state.identity);
  result.stars = guests.stars(state.identity);
  {
    const core::SystemWallClock shop_clock;
    const auto shop = guests.shop(state.identity, catalog.shop_rules(), now >= 0 ? now :
        static_cast<double>(shop_clock.unix_milliseconds()) / 1000);
    if (shop.locked && shop.offers.size() == 10) {
      result.locked_shop.emplace();
      for (std::size_t i = 0; i < shop.offers.size(); ++i) {
        const auto& offer = shop.offers[i];
        result.locked_shop->at(i) = {offer.type, static_cast<std::uint8_t>(offer.rarity), offer.discount};
      }
    }
  }
  const auto bonus = guests.bonus(state.identity);
  result.bonus_activated_at = bonus.activated_at;
  result.bonus_streak = bonus.streak;
  const auto hel_until = guests.hel_until(state.identity);
  if (hel_until > 0) result.hel_until = hel_until;
  const core::SystemWallClock clock;
  const auto npc = guests.npc_status(
      state.identity, static_cast<double>(clock.unix_milliseconds()) / 1000);
  if (npc.trade_ready_at > 0) {
    result.trader_used_at = npc.trade_ready_at - core::trader_cooldown;
  }
  if (npc.oracle_ready_at > 0) {
    result.oracle_used_at = npc.oracle_ready_at - core::oracle_cooldown;
  }
  if (npc.crystal_updated_at > 0) {
    result.crystal_energy_at = npc.crystal_updated_at;
    result.crystal_energy_spent = npc.crystal_debt;
  }
  for (const auto id : guests.talents(state.identity)) {
    result.talents.at(id / 8) |= static_cast<std::uint8_t>(1u << (id % 8));
  }
  for (const auto& entry : guests.inventory(state.identity)) {
    if (entry.count < 0 ||
        static_cast<std::uint64_t>(entry.count) > std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("Inventory count exceeds the current client profile limit");
    }
    result.inventory[wire::inventory_slot_index(entry.type, entry.rarity)] =
        static_cast<std::uint32_t>(entry.count);
  }
  for (const auto& entry : guests.mob_defeats(state.identity)) {
    constexpr auto rarities = wire::GuestProfile::gallery_rarities;
    if (entry.type < wire::GuestProfile::gallery_species && entry.rarity < rarities) {
      result.mob_defeats[entry.type * rarities + entry.rarity] = entry.count;
    }
  }
  return result;
}

void apply_change(wire::GuestProfile& profile, const store::ProfileChange& change) {
  using Kind = store::ProfileChange::Kind;
  if (change.kind == Kind::pickup) {
    auto& count = profile.inventory[wire::inventory_slot_index(change.type, change.rarity)];
    if (change.quantity > std::numeric_limits<std::uint32_t>::max() - count) {
      throw std::runtime_error("Inventory count exceeds the current client profile limit");
    }
    count += static_cast<std::uint32_t>(change.quantity);
  } else if (change.kind == Kind::defeat) {
    profile.experience = change.experience;
    constexpr auto rarities = wire::GuestProfile::gallery_rarities;
    if (change.type < wire::GuestProfile::gallery_species &&
        static_cast<unsigned>(change.rarity) < rarities) {
      profile.mob_defeats[change.type * rarities + change.rarity] +=
          static_cast<std::uint32_t>(change.quantity);
    }
  }
  // Equipment changes leave owned counts intact. Slots use their own projection.
}
}  // namespace

bool Session::append_profile_commands(std::vector<wire::ReliableCommand>& commands,
                                      std::uint32_t tick) {
  // A reward can commit after the batch read or while a request is deferred.
  // Use the version actually encoded to bound both notices and their receipt.
  auto& state = *state_;
  const auto profile = stored_profile(sessions_.guests_, state, *sessions_.world_->catalog(), sessions_.router_,
                                      sessions_.unix_seconds(), &state.profile_version);
  if (state.sent_profile_version < state.profile_version) {
    const auto pickups = sessions_.guests_.try_pickup_range(
        state.identity, state.sent_profile_version, state.profile_version);
    if (!pickups) return false;
    for (const auto& pickup : *pickups) {
      commands.push_back({++state.reliable_sequence,
                          wire::pickup_notice_command(pickup.type, pickup.rarity,
                                                      static_cast<std::uint32_t>(pickup.count))});
    }
  }
  commands.push_back({++state.reliable_sequence, wire::profile_command(profile)});
  state.sent_profile_version = state.profile_version;
  state.ban_profile_pending = false;
  state.profile_refresh_pending = false;
  state.track_profile(tick);
  return true;
}

wire::GuestProfile stored_profile(store::Guests& guests, const LogicalSession& state,
                                  const world::WorldCatalog& catalog,
                                  const WorldRouter* router, double now, std::uint64_t* read_version) {
  auto version = guests.profile_version(state.identity);
  auto cached = state.cached_profile;
  if (cached && cached->identity != state.identity) {
    cached.reset();
  }
  if (!cached || cached->version != version) {
    std::vector<store::ProfileChange> changes;
    const bool complete = guests.profile_changes(
        state.identity, cached ? cached->version : version, version, changes);
    auto next = std::make_shared<CachedProfile>();
    bool stable = true;
    if (cached && complete) {
      *next = *cached;
      for (const auto& change : changes) apply_change(next->profile, change);
    } else {
      next->identity = state.identity;
      // A WAL writer may commit during the cold read. Retry against the
      // new version, but do not hold up publication under continuous writes.
      for (unsigned attempt = 1; ; ++attempt) {
        next->profile = load_profile(guests, state, catalog, now);
        next->visited = guests.visited_maps(state.identity);
        const auto after = guests.profile_version(state.identity);
        stable = after == version;
        if (stable || attempt == 3) break;
        version = after;
      }
    }
    next->version = version;
    if (stable) state.cached_profile = next;
    cached = std::move(next);
  }
  if (read_version) *read_version = cached->version;
  auto result = cached->profile;
  if (state.is_split() && state.active_split_part > 0 &&
      state.active_split_part < state.split_parts.size()) {
    result.talents.fill(0);
    for (const auto id : state.split_parts[state.active_split_part].talents) {
      result.talents.at(id / 8) |= static_cast<std::uint8_t>(1u << (id % 8));
    }
  }
  if (guests.transient()) result.experience = 0;
  result.nickname = state.name;
  result.ban_until = state.ban_until;
  const auto selected = router ? router->selected_map(state.account)
                               : state.world ? state.world->map().map_id() : std::string{};
  for (const auto& map : cached->visited) {
    if (!selectable_main_map(router, state.world, map)) {
      continue;
    }
    for (std::size_t index = 0; index < main_maps.size(); ++index) {
      if (map == main_maps[index]) {
        result.visited_main_maps |= std::uint16_t(1u << index);
        if (map == selected) {
          result.selected_main_map = static_cast<std::uint8_t>(index);
        }
      }
    }
  }
  return result;
}

wire::PlayerSettings stored_settings(store::Guests& guests, const LogicalSession& state) {
  const auto saved = guests.settings(state.identity);
  wire::PlayerSettings result;
  result.auto_save = saved.auto_save;
  result.auto_activate_bonus = saved.auto_activate_bonus;
  result.hide_other_petals = saved.hide_other_petals;
  result.extra_fields = saved.extra_fields;
  const auto social = guests.social_settings(state.identity);
  result.auto_join_squads = social.auto_join_squads;
  result.receive_squad_invites = social.receive_squad_invites;
  result.local_chat = social.local_chat;
  result.whispers = social.whispers;
  result.squad_chat = social.squad_chat;
  result.guild_chat = social.guild_chat;
  for (const auto& preset : saved.loadouts) {
    wire::SavedLoadout loadout;
    loadout.index = preset.index;
    loadout.zoom = preset.zoom;
    for (const auto& item : preset.equipment) {
      loadout.equipment.at(item.slot) = {item.type, static_cast<std::uint8_t>(item.rarity)};
    }
    result.loadouts.push_back(loadout);
  }
  return result;
}

void Sessions::bind_identity(LogicalSession& state, const std::string& identity) {
  if (!state.identity.empty() && state.identity != identity) {
    leave_squad(state.identity);
    if (router_) {
      router_->reset_document(state.account, router_->persistent_map(state.account));
    }
    state.profile_deliveries.clear();
    // The first absolute profile for a different account establishes a new
    // baseline. Its version cannot be compared to the previous account's.
    state.sent_profile_version = guests_.profile_version(identity);
    state.social_outbox.clear();
    state.social_projection.clear();
    state.guild_tag_projection.clear();
    state.pending_forge.reset();
  }
  state.identity = identity;
  state.administrator = guests_.is_admin(identity);
  state.access = guests_.account_access(identity);
  state.public_id = store::public_account_id(identity);
  guests_.claim_daily_stars(identity, unix_seconds());
  state.login_stars_day = static_cast<std::int64_t>(std::floor((unix_seconds() + 8 * 3600) / 86400));
  state.ban_until = guests_.ban_until(identity, unix_seconds());
  state.ban_applied = false;
  state.social_settings = guests_.social_settings(identity);
  state.ui_preferences = guests_.ui_preferences(identity);
  const auto settings = guests_.settings(identity);
  state.hide_other_petals = settings.hide_other_petals;
  state.selected_loadout = static_cast<std::uint8_t>(settings.selected_loadout.value_or(0));
  state.name = guests_.name(identity);
  state.account = account_from_token(identity);
  guests_.settle_equipment_slots(identity);
  state.equipment = stored_equipment(guests_, identity);
  state.deferred_equipment_resize = false;
  state.split_parts.clear();
  state.active_split_part = 0;
  state.last_split_handles.clear();
  state.base_player_handle = limits::first_player_entity_handle;
  state.entity_handle = state.base_player_handle;
  const auto saved_world = guests_.world_progress(identity);
  if (router_) {
    router_->restore_hel_until(state.account, guests_.hel_until(identity));
    router_->reset_document(state.account, saved_world ? saved_world->selected_map : "");
  } else {
    world_->expire_account(state.account);
    world_->clear_checkpoint(state.account);
    world_->set_reentry_point(state.account, std::nullopt);
  }
  const auto* previous_world = state.world;
  state.world = router_ ? router_->world_for(state.account) : world_;
  refresh_shop_projection(*world_->catalog());
  state.shop_projection = shop_projection_;
  if (const auto found = by_identity_.find(identity); found != by_identity_.end()) {
    if (const auto replaced = found->second.lock(); replaced && replaced.get() != &state) {
      // A new document may retire a private room before the old sockets close.
      leave_squad(identity);
      replaced->world = nullptr;
      replaced->pending_forge.reset();
    }
  }
  if (previous_world && previous_world != state.world) {
    state.start_page_pending = true;
    state.start_page_map_pending = true;
    state.last_confirmed_tick = 0;
  }
  state.world_progress_pending = true;
  enqueue_progression(state, guests_);
  const auto spawn = state.world->map().spawn_point();
  state.entity_x = static_cast<float>(spawn.x);
  state.entity_y = static_cast<float>(spawn.y);
  if (!state.name.empty()) {
    state.world->enqueue_name(state.account, state.name);
  }
  state.world->enqueue_loadout(state.account, world_loadout(state.equipment));
}

void Sessions::refresh_shop_projection(const world::WorldCatalog& catalog) {
  if (rift_mode()) {
    shop_projection_.reset();
    return;
  }
  const auto now = unix_seconds();
  if (shop_projection_ && now < shop_next_refresh_) {
    return;
  }
  const auto shop = guests_.shop({}, catalog.shop_rules(), now);
  wire::ShopOffers offers{};
  for (std::size_t i = 0; i < shop.offers.size(); ++i) {
    const auto& offer = shop.offers[i];
    offers.at(i) = {offer.type, static_cast<std::uint8_t>(offer.rarity), offer.discount};
  }
  shop_projection_ = std::make_shared<const Bytes>(
      wire::world_shop_delta(region_handle, offers, shop.next_refresh_at));
  shop_next_refresh_ = shop.next_refresh_at;
}

void Session::refresh_equipment() {
  refresh_loadout(*state_, sessions_.guests_);
}

void Session::settle_equipment_slots() {
  if (!state_->deferred_equipment_resize ||
      (state_->playing && state_->world &&
       state_->world->locked_bandage_slot(state_->account))) {
    return;
  }
  sessions_.guests_.settle_equipment_slots(state_->identity);
  clear_petal_slots(*state_, state_->pending_deletions);
  refresh_equipment();
}

void Sessions::refresh_admin_profile(const std::string& identity) {
  const auto found = by_identity_.find(identity);
  const auto state = found == by_identity_.end() ? nullptr : found->second.lock();
  if (!state) {
    return;
  }
  if (state->world) {
    enqueue_progression(*state, guests_);
  }
  refresh_loadout(*state, guests_);
}

store::PlayerUiPreferences Sessions::ui_preferences(const std::string& identity) const {
  return guests_.ui_preferences(identity);
}

bool Sessions::set_ui_preferences(const std::string& identity,
                                  std::optional<bool> auto_switch_talents,
                                  std::optional<bool> hide_low_rarity_drops) {
  auto prefs = guests_.ui_preferences(identity);
  if (auto_switch_talents) prefs.auto_switch_talents = *auto_switch_talents;
  if (hide_low_rarity_drops) prefs.hide_low_rarity_drops = *hide_low_rarity_drops;
  if (!guests_.save_ui_preferences(identity, prefs)) {
    return false;
  }
  for (const auto& [token, state] : sessions_) {
    if (state->identity == identity) {
      state->ui_preferences = prefs;
    }
  }
  return true;
}

Sessions::TalentPresetsState Sessions::talent_presets_state(const std::string& identity) const {
  TalentPresetsState state;
  const auto prefs = guests_.ui_preferences(identity);
  state.active_slot = prefs.active_talent_preset;
  state.presets = guests_.talent_presets(identity);
  return state;
}

Sessions::TalentPresetsState Sessions::mutate_talent_preset(const std::string& identity,
                                                            std::string_view action,
                                                            std::uint32_t slot) {
  TalentPresetsState response;
  if (slot >= 5) {
    response.ok = false;
    response.error = "invalid-talent-preset";
    return response;
  }
  const auto found = by_identity_.find(identity);
  const auto live = found == by_identity_.end() ? nullptr : found->second.lock();
  if (action == "save") {
    if (!guests_.save_talent_preset(identity, slot, std::nullopt, true)) {
      response.ok = false;
      response.error = guests_.transient() ? "unavailable-in-rift" : "unknown-account";
      return response;
    }
    if (live) live->ui_preferences.active_talent_preset = static_cast<int>(slot);
  } else if (action == "delete") {
    if (!guests_.delete_talent_preset(identity, slot)) {
      response.ok = false;
      response.error = guests_.transient() ? "unavailable-in-rift" : "unknown-account";
      return response;
    }
    if (live && live->ui_preferences.active_talent_preset == static_cast<int>(slot)) {
      live->ui_preferences.active_talent_preset = -1;
    }
  } else if (action == "load") {
    const auto prefs = guests_.ui_preferences(identity);
    const auto existing = guests_.talent_presets(identity);
    if (guests_.settings(identity).auto_save && prefs.active_talent_preset >= 0 &&
        prefs.active_talent_preset < 5 &&
        static_cast<std::uint32_t>(prefs.active_talent_preset) != slot) {
      const bool active_saved = std::any_of(existing.begin(), existing.end(), [&](const auto& p) {
        return p.slot == static_cast<std::uint32_t>(prefs.active_talent_preset);
      });
      if (active_saved) {
        guests_.save_talent_preset(identity, static_cast<std::uint32_t>(prefs.active_talent_preset),
                                   std::nullopt, false);
      }
    }
    std::uint32_t min_slots = 0;
    if (live && live->playing && live->world) {
      if (const auto locked = live->world->locked_bandage_slot(live->account)) {
        min_slots = std::max(min_slots, static_cast<std::uint32_t>(*locked + 1));
      }
      if (const auto* player = live->world->players().find_account(live->account);
          player && player->phase == sim::PlayerPhase::alive) {
        const auto slots = std::min<std::size_t>(guests_.equipment_slots(identity),
                                                 live->equipment.size());
        for (std::size_t s = 0; s < slots; ++s) {
          const auto type = live->equipment[s].type;
          if (type == world::client_petal(world::Petal::corruption) ||
              type == world::client_petal(world::Petal::splitter)) {
            min_slots = std::max(min_slots, static_cast<std::uint32_t>(s + 1));
          }
        }
      }
    }
    const auto outcome = guests_.apply_talent_preset(identity, slot, min_slots);
    if (!outcome.committed) {
      response.ok = false;
      response.error = outcome.error.empty() ? "talent-preset-failed" : outcome.error;
      return response;
    }
    if (live) {
      live->ui_preferences.active_talent_preset = static_cast<int>(slot);
      live->profile_version = std::max(live->profile_version, outcome.version);
      if (live->world) {
        enqueue_progression(*live, guests_);
      }
      clear_petal_slots(*live, live->pending_deletions);
      refresh_loadout(*live, guests_);
    }
  } else {
    response.ok = false;
    response.error = "invalid-request";
    return response;
  }
  return talent_presets_state(identity);
}

namespace {
std::string encode_base64(std::span<const std::uint8_t> bytes) {
  static constexpr char alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  for (std::size_t i = 0; i < bytes.size(); i += 3) {
    const std::uint32_t n = (static_cast<std::uint32_t>(bytes[i]) << 16) |
                            (i + 1 < bytes.size() ? static_cast<std::uint32_t>(bytes[i + 1]) << 8 : 0) |
                            (i + 2 < bytes.size() ? static_cast<std::uint32_t>(bytes[i + 2]) : 0);
    out.push_back(alphabet[(n >> 18) & 63]);
    out.push_back(alphabet[(n >> 12) & 63]);
    out.push_back(i + 1 < bytes.size() ? alphabet[(n >> 6) & 63] : '=');
    out.push_back(i + 2 < bytes.size() ? alphabet[n & 63] : '=');
  }
  return out;
}

std::optional<std::vector<std::uint8_t>> decode_base64(std::string_view input) {
  auto value = [](char ch) -> int {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+' || ch == '-') return 62;
    if (ch == '/' || ch == '_') return 63;
    return -1;
  };
  std::string compact;
  compact.reserve(input.size());
  for (const char ch : input) {
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
    compact.push_back(ch);
  }
  if (compact.empty()) return std::nullopt;
  // Accept unpadded base64url as well as standard padded base64.
  while (!compact.empty() && compact.back() == '=') compact.pop_back();
  if (compact.size() % 4 == 1 || compact.size() > 8192) return std::nullopt;
  std::vector<std::uint8_t> out;
  out.reserve(compact.size() * 3 / 4);
  for (std::size_t i = 0; i < compact.size(); i += 4) {
    const int a = value(compact[i]);
    const int b = value(compact[i + 1]);
    const int c = i + 2 < compact.size() ? value(compact[i + 2]) : -2;
    const int d = i + 3 < compact.size() ? value(compact[i + 3]) : -2;
    if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && d != -2)) {
      return std::nullopt;
    }
    out.push_back(static_cast<std::uint8_t>((a << 2) | (b >> 4)));
    if (c >= 0) out.push_back(static_cast<std::uint8_t>(((b & 15) << 4) | (c >> 2)));
    if (d >= 0) out.push_back(static_cast<std::uint8_t>(((c & 3) << 6) | d));
  }
  return out;
}

std::vector<std::uint8_t> encode_loadouts_field(const std::vector<store::SavedLoadout>& loadouts) {
  wire::Writer writer;
  std::uint32_t previous{};
  for (const auto& loadout : loadouts) {
    const auto next = loadout.index + 1;
    if (next <= previous || next > wire::limits::maximum_loadout_slots ||
        !std::isfinite(loadout.zoom) || loadout.zoom < 0) {
      continue;
    }
    writer.varuint((next - previous) xor wire::protocol::tags::xor_mask);
    wire::Equipment slots{};
    for (const auto& item : loadout.equipment) {
      if (item.slot < slots.size()) {
        slots[item.slot] = {item.type, static_cast<std::uint8_t>(item.rarity)};
      }
    }
    for (const auto& item : slots) {
      writer.varuint(item.type);
      if (item.type) writer.u8(item.rarity);
    }
    writer.f32(loadout.zoom);
    previous = next;
  }
  writer.varuint(wire::protocol::tags::end);
  return std::move(writer.bytes);
}

std::optional<std::vector<wire::SavedLoadout>> decode_loadouts_blob(
    std::span<const std::uint8_t> bytes) {
  if (bytes.empty() || bytes.size() > 4096) return std::nullopt;
  // 1. Canonical field-2 loadouts blob (cumulative XOR-1 tags + 20 descriptors + f32 zoom + 0).
  try {
    wire::Reader value(bytes);
    std::vector<wire::SavedLoadout> loadouts;
    std::uint32_t loadout_tag{};
    for (;;) {
      const auto step = value.varuint() xor wire::protocol::tags::xor_mask;
      if (!step) break;
      if (step > wire::limits::maximum_loadout_slots - loadout_tag) {
        throw std::runtime_error("Invalid saved loadout index");
      }
      loadout_tag += step;
      wire::SavedLoadout loadout;
      loadout.index = loadout_tag - 1;
      for (auto& item : loadout.equipment) {
        item.type = value.varuint();
        if (item.type) item.rarity = value.u8();
      }
      loadout.zoom = value.f32();
      if (!std::isfinite(loadout.zoom) || loadout.zoom < 0) {
        throw std::runtime_error("Invalid saved loadout zoom");
      }
      loadouts.push_back(loadout);
    }
    if (!value.empty()) throw std::runtime_error("Trailing saved loadouts");
    return loadouts;
  } catch (const std::exception&) {
  }
  // 2. Also accept a full player_settings payload (with or without leading command byte).
  try {
    std::span<const std::uint8_t> payload = bytes;
    if (payload.size() > 1 && payload.front() == wire::protocol::server_command::settings) {
      payload = payload.subspan(1);
    }
    auto parsed = wire::parse_player_settings(payload);
    if (!parsed.loadouts.empty()) return std::move(parsed.loadouts);
  } catch (const std::exception&) {
  }
  return std::nullopt;
}
}  // namespace

Sessions::LoadoutsTransferState Sessions::export_loadouts(const std::string& identity) const {
  LoadoutsTransferState result;
  const auto saved = guests_.settings(identity);
  auto loadouts = saved.loadouts;
  std::sort(loadouts.begin(), loadouts.end(),
            [](const auto& left, const auto& right) { return left.index < right.index; });
  const auto encoded = encode_loadouts_field(loadouts);
  result.count = loadouts.size();
  result.data = encode_base64(encoded);
  return result;
}

Sessions::LoadoutsTransferState Sessions::import_loadouts(const std::string& identity,
                                                          std::string_view encoded) {
  LoadoutsTransferState result;
  const auto decoded = decode_base64(encoded);
  if (!decoded) {
    result.ok = false;
    result.error = "invalid-loadouts";
    return result;
  }
  const auto parsed = decode_loadouts_blob(*decoded);
  if (!parsed || parsed->empty()) {
    result.ok = false;
    result.error = "invalid-loadouts";
    return result;
  }
  const auto* catalog = world_ ? world_->catalog() : nullptr;
  std::vector<store::SavedLoadout> loadouts;
  loadouts.reserve(parsed->size());
  for (const auto& saved : *parsed) {
    store::SavedLoadout loadout;
    loadout.index = saved.index;
    loadout.zoom = saved.zoom;
    for (std::uint32_t slot = 0; slot < saved.equipment.size(); ++slot) {
      const auto& item = saved.equipment[slot];
      if (!item.type) continue;
      if (catalog) {
        const auto type = world::petal_from_client(item.type);
        const auto rarity = world::rarity_from_client(item.rarity);
        if (!type || !rarity) {
          result.ok = false;
          result.error = "invalid-loadouts";
          return result;
        }
      }
      loadout.equipment.push_back({slot, item.type, item.rarity});
    }
    loadouts.push_back(std::move(loadout));
  }
  static std::atomic<std::uint64_t> import_counter{1};
  const auto key = "loadout-import-" + std::to_string(import_counter.fetch_add(1));
  const auto outcome =
      guests_.save_settings(identity, key, loadouts, std::nullopt, std::nullopt, {});
  if (!outcome.error.empty()) {
    result.ok = false;
    result.error = outcome.error;
    return result;
  }
  if (const auto found = by_identity_.find(identity); found != by_identity_.end()) {
    if (const auto live = found->second.lock(); live && live->reliable_credit()) {
      auto command = wire::player_settings_command(stored_settings(guests_, *live));
      live->pending_reliable_bytes += command.size();
      live->pending_reliable.push_back({{++live->reliable_sequence, std::move(command)}});
    }
  }
  auto exported = export_loadouts(identity);
  exported.count = loadouts.size();
  return exported;
}

void Sessions::refresh_admin_ban(const std::string& identity) {
  const auto until = guests_.ban_until(identity, unix_seconds());
  // Include replaced documents and every socket in a pooled logical session.
  for (const auto& [token, state] : sessions_) {
    if (state->identity != identity) continue;
    state->ban_until = until;
    state->ban_profile_pending = true;
    state->ban_applied = false;
  }
}

bool Sessions::release_admin_hel(const std::string& identity, bool move_to_garden) {
  const auto account = account_from_token(identity);
  const auto found = by_identity_.find(identity);
  const auto state = found == by_identity_.end() ? nullptr : found->second.lock();
  bool moved = false;
  if (router_) {
    if (state) {
      const bool was_playing = state->playing;
      moved = router_->release_from_hel(state->account, move_to_garden,
                                        core::ConnectionId(state->control_connection), state->life,
                                        was_playing);
      auto* destination = router_->world_for(state->account);
      if (moved && was_playing && destination && destination != state->world &&
          !destination->players().find_account(state->account)) {
        // A corpse in Hel returned via select_start_map resumes on the Garden home screen.
        state->playing = false;
        state->spawn_pending = false;
      }
    } else {
      moved = router_->release_from_hel(account, move_to_garden);
    }
  }
  if (state) {
    state->cached_profile.reset();
    refresh_admin_profile(identity);
    social_notice(*state, moved ? "[ADMIN] 管理员已解除你的地狱禁足并将你送回花园。"
                                : "[ADMIN] 管理员已解除你的地狱禁足。");
  }
  return moved;
}

void Sessions::refresh_admin_hel(const std::string& identity) {
  const auto account = account_from_token(identity);
  if (router_) {
    router_->restore_hel_until(account, guests_.hel_until(identity));
  }
  if (const auto found = by_identity_.find(identity); found != by_identity_.end()) {
    if (const auto state = found->second.lock()) {
      state->cached_profile.reset();
    }
  }
  refresh_admin_profile(identity);
}

void Sessions::notify_admin_message(const std::string& identity, std::string_view message) {
  if (const auto found = by_identity_.find(identity); found != by_identity_.end()) {
    if (const auto state = found->second.lock()) {
      social_notice(*state, message);
    }
  }
}

ServerRuntimeStatus Sessions::server_runtime_status() const {
  ServerRuntimeStatus status;
  if (lifecycle_hooks_.uptime_seconds) {
    status.uptime_seconds = lifecycle_hooks_.uptime_seconds();
  }
  if (lifecycle_hooks_.active_connections) {
    status.active_connections = lifecycle_hooks_.active_connections();
  }
  if (lifecycle_hooks_.scheduled_lifecycle) {
    status.scheduled = lifecycle_hooks_.scheduled_lifecycle();
  }
  status.online_players = online_identities().size();
  std::map<std::string, const world::WorldInstance*> maps;
  if (router_) {
    for (const auto& [id, resource] : router_->maps()) {
      (void)resource;
      if (id == "crystal_room") continue;
      maps.emplace(id, nullptr);
    }
    for (const auto& [id, instance] : router_->worlds()) {
      if (id == "crystal_room" || id.starts_with("crystal_room:")) continue;
      maps[id] = instance;
    }
  } else if (world_) {
    maps.emplace(world_->map().map_id(), world_);
  }
  for (const auto& [id, instance] : maps) {
    ServerRuntimeStatus::MapStats entry;
    entry.id = id;
    entry.loaded = instance != nullptr;
    if (instance) {
      ++status.active_worlds;
      const auto counts = instance->admin_entity_counts();
      entry.tick = instance->tick();
      entry.players = counts.players;
      entry.mobs = counts.mobs;
      entry.rare_mobs = counts.rare_mobs;
      entry.drops = counts.drops;
      entry.entities = counts.entities;
      entry.pyramid_changing = instance->pyramid_changing();
      status.total_mobs += counts.mobs;
      status.total_drops += counts.drops;
    }
    status.maps.push_back(std::move(entry));
  }
  return status;
}

bool Sessions::schedule_server_lifecycle(ScheduledLifecycle::Mode mode, std::uint32_t delay_seconds,
                                         std::string reason, std::string requested_by) {
  if (!lifecycle_hooks_.schedule_lifecycle) return false;
  return lifecycle_hooks_.schedule_lifecycle(mode, delay_seconds, std::move(reason),
                                             std::move(requested_by));
}

bool Sessions::cancel_server_lifecycle(std::string cancelled_by) {
  if (!lifecycle_hooks_.cancel_lifecycle) return false;
  return lifecycle_hooks_.cancel_lifecycle(std::move(cancelled_by));
}

Sessions::AdminActionOutcome Sessions::kick_admin_player(const std::string& identity,
                                                         std::string_view reason) {
  const auto account = account_from_token(identity);
  const auto found = by_identity_.find(identity);
  const auto state = found == by_identity_.end() ? nullptr : found->second.lock();
  std::size_t closed = 0;
  if (lifecycle_hooks_.kick_account) {
    closed = lifecycle_hooks_.kick_account(account, reason.empty() ? "Kicked by administrator" : reason);
  }
  bool was_online = closed > 0;
  if (state) {
    was_online = was_online || !state->connections.empty() || state->playing;
    leave_squad(identity);
    if (state->world) {
      state->world->expire_account(state->account);
    }
    state->playing = false;
    state->spawn_pending = false;
    state->transfer_pending = false;
  }
  if (!was_online) return {false, "player-offline", 0, {}};
  return {true, {}, closed, state && state->world ? state->world->map().map_id() : std::string{}};
}

Sessions::AdminActionOutcome Sessions::kill_admin_player(const std::string& identity) {
  const auto state = online(identity);
  if (!state || !state->world || !state->playing) {
    return {false, "player-not-playing", 0, {}};
  }
  if (!state->world->kill_player(state->account)) {
    return {false, "player-not-alive", 0, state->world->map().map_id()};
  }
  return {true, {}, 1, state->world->map().map_id()};
}

Sessions::AdminActionOutcome Sessions::heal_admin_player(const std::string& identity) {
  const auto state = online(identity);
  if (!state || !state->world || !state->playing) {
    return {false, "player-not-playing", 0, {}};
  }
  if (!state->world->heal_or_revive_player(state->account)) {
    return {false, "player-not-playing", 0, state->world->map().map_id()};
  }
  social_notice(*state, "[ADMIN] 管理员为你恢复了满血 / 复活。");
  return {true, {}, 1, state->world->map().map_id()};
}

Sessions::AdminActionOutcome Sessions::teleport_admin_player(const std::string& identity,
                                                             const std::string& map_id,
                                                             std::optional<core::Vec2> position) {
  if (map_id.empty() || map_id == "crystal_room" || map_id.starts_with("crystal_room:") ||
      map_id.starts_with("mound-")) {
    return {false, "unknown-map", 0, {}};
  }
  const auto state = online(identity);
  if (!state || !state->world) {
    return {false, "player-offline", 0, {}};
  }
  if (!selectable_main_map(router_, world_, map_id)) {
    return {false, "unknown-map", 0, {}};
  }
  if (state->world->map().map_id() == map_id) {
    if (!state->playing) {
      return {true, {}, 1, map_id};
    }
    const core::Vec2 dest = position ? *position : state->world->spawn_point();
    const auto landed = state->world->teleport_player(state->account, dest);
    if (!landed) {
      return {false, "invalid-destination", 0, map_id};
    }
    state->entity_x = static_cast<float>(landed->x);
    state->entity_y = static_cast<float>(landed->y);
    social_notice(*state, "[ADMIN] 管理员已将你传送至 " + map_id + "。");
    return {true, {}, 1, map_id};
  }
  if (!router_) {
    return {false, "unknown-map", 0, {}};
  }
  if (state->playing) {
    const auto op = router_->admin_teleport(
        state->account, core::ConnectionId(state->control_connection), state->life, map_id,
        position);
    if (!op.committed()) {
      return {false, std::string(transfer_reason_name(op.reason)), 0, map_id};
    }
  } else if (!router_->restore_map(state->account, map_id)) {
    return {false, "unknown-map", 0, map_id};
  }
  social_notice(*state, "[ADMIN] 管理员已将你传送至地图 " + map_id + "。");
  return {true, {}, 1, map_id};
}

bool Session::update_ban() {
  if (!state_->ban_until) return false;
  if (*state_->ban_until <= sessions_.unix_seconds()) {
    state_->ban_until.reset();
    state_->ban_profile_pending = true;
    return false;
  }
  if (!state_->ban_applied) {
    if (sessions_.current(state_)) {
      if (state_->playing || state_->transfer_pending) leave_world();
      sessions_.leave_squad(state_->identity);
    }
    state_->pending_input.reset();
    state_->pending_forge.reset();
    state_->ban_applied = true;
  }
  return true;
}

std::string Session::select_start_map(std::uint32_t selector) {
  if (state_->playing) {
    return "map-selection-requires-home";
  }
  if (!sessions_.router_ || selector >= main_maps.size()) {
    return "map-unavailable";
  }
  const std::string map(main_maps[selector]);
  if (map != "hel" && sessions_.router_->hel_locked(state_->account)) return "hel-locked";
  const auto visited = sessions_.guests_.visited_maps(state_->identity);
  if (std::find(visited.begin(), visited.end(), map) == visited.end()) {
    return "map-not-visited";
  }
  if (!selectable_main_map(sessions_.router_, state_->world, map) ||
      !sessions_.router_->select_start_map(state_->account, map)) {
    return "map-unavailable";
  }
  state_->world_progress_pending = true;
  sync_world(true);
  return {};
}

}  // namespace florr::app
