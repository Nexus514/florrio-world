#include "app/session.hpp"
#include "core/json.hpp"
#include "wire/localized_chat.hpp"
#include "app/session_profile.hpp"
#include "app/world_projection.hpp"
#include "app/world_router.hpp"
#include "wire/identity.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace florr::app {
namespace {
std::uint32_t remaining_rift_seconds(double elapsed) {
  return static_cast<std::uint32_t>(std::ceil(
      std::max(0.0, limits::rift_duration_seconds - elapsed)));
}
}
bool Sessions::join_rift(LogicalSession& state) {
  if (!rift_mode()) return true;
  const auto [start_min, start_biome] = guests_.rift_starting_config();
  if (!rift_started_) {
    const double dur = static_cast<double>(limits::rift_duration_seconds);
    rift_start_elapsed_ = std::clamp(dur - start_min * 60.0, 0.0, dur);
    rift_elapsed_ = rift_start_elapsed_;
    const auto rem_min = static_cast<unsigned>(std::ceil(std::max(0.0, dur - rift_elapsed_) / 60.0));
    rift_ending_notice_ = rem_min <= 5 ? rem_min : 0u;
  }
  if (rift_ended_ || (rift_elapsed_ - rift_start_elapsed_) >= 600 ||
      rift_players_.contains(state.account) || rift_players_.size() >= 150) return false;
  RiftPlayer participant;
  participant.identity = state.identity;
  rift_players_.emplace(state.account, std::move(participant));
  rift_started_ = true;
  state.rift = true;
  state.rift_seconds = rift_elapsed_;
  state.rift_time_left = remaining_rift_seconds(rift_elapsed_);
  if (router_) {
    const double sh = guests_.rift_starting_shield();
    const double imm = guests_.rift_starting_immunity();
    if (start_biome != "br/main" && router_->maps().contains(start_biome)) {
      if (router_->rift_move(state.account, core::ConnectionId(state.control_connection), start_biome)) {
        if (auto* dest = router_->world_for(state.account)) {
          state.world = dest;
          dest->set_rift_elapsed(rift_elapsed_);
          dest->set_rift_starting_shield(sh);
          dest->set_rift_spawn_immunity(imm);
          dest->enqueue_name(state.account, state.name);
          dest->enqueue_loadout(state.account, world_loadout(state.equipment));
          dest->set_rift_slots(state.account, guests_.equipment_slots(state.identity));
          dest->enqueue_level(state.account, 1);
        }
      }
    }
    for (const auto& [route, instance] : router_->worlds()) {
      (void)route;
      instance->set_rift_starting_shield(sh);
      instance->set_rift_spawn_immunity(imm);
      instance->set_rift_elapsed(rift_elapsed_);
    }
  }
  return true;
}
bool Sessions::revive_rift(LogicalSession& state) {
  const auto found = rift_players_.find(state.account);
  if (!rift_mode() || rift_ended_ || found == rift_players_.end() ||
      found->second.left || found->second.revived || rift_elapsed_ >= 600 ||
      state.rift_dead_at < 0 || !state.world) return false;
  const auto* player = state.world->players().find_account(state.account);
  if (!player || player->phase != sim::PlayerPhase::dead) return false;
  found->second.revived = true;
  found->second.revive_at = std::max(rift_elapsed_, state.rift_dead_at + 15);
  state.rift_revive_used = true;
  state.rift_revive_pending = true;
  return true;
}
void Sessions::rift_death(world::WorldInstance& instance, const world::RiftDeath& event) {
  const auto* record = instance.players().find_life(event.life);
  if (!record) return;
  const auto participant = rift_players_.find(record->account);
  if (participant == rift_players_.end() || participant->second.death == event.life) return;
  participant->second.death = event.life;
  const auto current = by_identity_.find(participant->second.identity);
  const auto state = current == by_identity_.end() ? nullptr : current->second.lock();
  if (state) {
    state->rift_dead_at = rift_elapsed_;
    state->rift_revive_pending = false;
  }
  if (rift_ended_) return;
  if (event.killer.valid() && event.killer != record->account) {
    const auto killer = rift_players_.find(event.killer);
    if (killer != rift_players_.end() && !killer->second.left) {
      const auto score = guests_.experience(participant->second.identity);
      guests_.add_score(killer->second.identity, score / 10 * 9 + score % 10 * 9 / 10);
    }
  }
  auto equipped = guests_.equipment(participant->second.identity);
  std::ranges::sort(equipped, [](const auto& a, const auto& b) {
    return a.rarity != b.rarity ? a.rarity > b.rarity : a.slot < b.slot;
  });
  if (equipped.size() > 3) equipped.resize(3);
  if (!equipped.empty()) {
    const auto key = "rift-death:" + std::to_string(instance.id().value()) + ":" +
                     std::to_string(event.life.value());
    const auto result = guests_.death_drop(participant->second.identity, key, equipped);
    if (result.committed && !result.replayed) {
      const auto first_drop = instance.drops().size();
      for (const auto& item : equipped) {
        const auto kind = world::petal_from_client(item.type);
        const auto rarity = world::rarity_from_client(static_cast<unsigned>(item.rarity));
        if (!kind || !rarity) continue;
        instance.spawn_drop(*kind, *rarity, event.position);
      }
      instance.spread_drops(first_drop, event.position);
      if (state) {
        state->equipment = {};
        for (const auto& item : guests_.equipment(state->identity))
          state->equipment.at(item.slot) = {item.type, static_cast<std::uint8_t>(item.rarity)};
        instance.enqueue_loadout(state->account, world_loadout(state->equipment));
      }
    }
  }
}
void Sessions::end_rift(std::optional<core::AccountId> winner) {
  if (rift_ended_) return;
  rift_ended_ = true;
  rift_ended_at_ = rift_elapsed_;
  broadcast_chat(wire::localized_notice("Chat/MatchEnded"));
  if (winner) {
    const auto name = guests_.name(rift_players_.at(*winner).identity);
    broadcast_chat(wire::localized_notice("Chat/MatchWinner", {std::string_view(name)}));
  }
  broadcast_notice("New Rift starting in 3 seconds...", {255, 225, 80});
  for (auto& [account, participant] : rift_players_) {
    if (participant.left) continue;
    const auto current = by_identity_.find(participant.identity);
    const auto state = current == by_identity_.end() ? nullptr : current->second.lock();
    if (!state || state->connections.empty() || !state->playing) {
      participant.left = true;
      continue;
    }
    participant.winner = winner == account;
    state->rift_time_left = 0;
    participant.revive_at = -1;
    state->rift_revive_pending = false;
    state->rift_eliminated = !participant.winner;
  }
}
void Sessions::update_rift(double dt) {
  if (!rift_mode() || !rift_started_) return;
  if (router_ && router_->stepping()) throw std::logic_error("Rift update requires a simulation boundary");
  rift_elapsed_ += dt;
  for (const auto& [route, instance] : router_->worlds()) {
    instance->set_rift_elapsed(rift_elapsed_);
    instance->set_rift_starting_shield(guests_.rift_starting_shield());
    instance->set_rift_spawn_immunity(guests_.rift_starting_immunity());
    for (const auto& death : instance->take_rift_deaths()) rift_death(*instance, death);
  }
  auto board = std::make_shared<world::HelScoreboard>();
  const auto time_left = rift_ended_ ? 0u : remaining_rift_seconds(rift_elapsed_);
  std::size_t pending{};
  for (auto& [account, participant] : rift_players_) {
    const auto current = by_identity_.find(participant.identity);
    const auto state = current == by_identity_.end() ? nullptr : current->second.lock();
    if (!state || state->connections.empty() || !state->playing) {
      if (!participant.left) {
        participant.left = true;
        router_->world_for(account)->enqueue_expire(account);
        // Continue still needs to publish and confirm the native start page.
        if (state && state->playing) state->rift_close = true;
      }
    }
    if (participant.left) continue;
    state->rift_seconds = rift_elapsed_;
    state->rift_time_left = time_left;
    state->rift_revive_used = participant.revived;
    auto* instance = router_->world_for(account);
    instance->set_rift_slots(account, guests_.equipment_slots(participant.identity));
    const auto* player = instance->players().find_account(account);
    if (!player || !player->life.valid()) { ++pending; continue; }
    if (!rift_ended_ && participant.revive_at >= 0) {
      if (player->phase == sim::PlayerPhase::alive) {
        guests_.reset_score(participant.identity);
        participant.revive_at = -1;
        state->rift_revive_pending = false;
        state->rift_dead_at = -1;
      } else {
        if (rift_elapsed_ >= participant.revive_at)
          instance->enqueue_respawn(player->controller, player->life);
        ++pending;
        continue;
      }
    }
    if (participant.revive_at >= 0) ++pending;
    if (!rift_ended_ && player->phase == sim::PlayerPhase::dead && !participant.revived &&
        rift_elapsed_ < 600 && state->rift_dead_at >= 0 &&
        rift_elapsed_ < state->rift_dead_at + 15) ++pending;
    if (participant.selected_at >= 0 && rift_elapsed_ >= participant.selected_at + 1)
      state->rift_close = true;
    if (player->phase != sim::PlayerPhase::alive) continue;
    const auto score = static_cast<std::uint64_t>(guests_.experience(participant.identity));
    if (auto* flower = instance->profile(player->body)) flower->hel_score = score;
    if (!rift_ended_) {
      ++board->alive;
      board->leaders.push_back({account, player->body, state->name, score});
    }
  }
  if (!rift_ended_) {
    std::ranges::sort(board->leaders, [](const auto& a, const auto& b) {
      return a.score != b.score ? a.score > b.score : a.account < b.account;
    });
    const auto winner = board->leaders.empty() ? std::optional<core::AccountId>{}
                                               : board->leaders.front().account;
    if (board->leaders.size() > 9) board->leaders.resize(9);
    for (const auto& [account, participant] : rift_players_) {
      const auto current = by_identity_.find(participant.identity);
      if (current != by_identity_.end()) if (const auto state = current->second.lock())
        state->rift_scoreboard = board;
    }
    if (rift_elapsed_ >= limits::rift_duration_seconds ||
        (rift_elapsed_ >= 600 && !pending && board->alive <= 1 && rift_players_.size() >= 2))
      end_rift(winner);
    else if (rift_elapsed_ >= 600 && !pending && board->alive == 0) end_rift({});
    const auto remaining = std::max(0.0, limits::rift_duration_seconds - rift_elapsed_);
    const auto minute = static_cast<unsigned>(std::ceil(remaining / 60));
    if (!rift_ended_ && minute <= 5 && minute != rift_ending_notice_) {
      rift_ending_notice_ = minute;
      broadcast_chat(wire::localized_notice("Chat/MatchEnding", {remaining}));
    }
  }
}
std::vector<bool> Sessions::rift_pickups(std::span<const world::PickupRequest> requests) {
  std::vector<bool> result;
  result.reserve(requests.size());
  for (const auto& [account, item] : requests) {
    auto participant = rift_players_.find(account);
    if (!item || participant == rift_players_.end()) { result.push_back(false); continue; }
    auto* instance = router_->world_for(account);
    if (instance->map().map_id() != "br/victory") {
      const auto claims = pickup_claims({&requests[result.size()], 1});
      const bool collected = !claims.empty() && guests_.claim_pickups(claims, rules_version_).front();
      result.push_back(collected);
      if (collected) refresh_admin_profile(participant->second.identity);
      continue;
    }
    auto& player = participant->second;
    const auto type = world::client_petal(item->kind);
    const auto rarity = static_cast<int>(world::client_rarity(item->rarity));
    if (!player.winner || !player.receipt.empty() || !rift_reward_issuer_ ||
        !((type == 1 && rarity == 7) || (type == 118 && rarity == 9))) {
      result.push_back(false);
      continue;
    }
    player.receipt = rift_reward_issuer_(type, rarity);
    player.selected_at = rift_elapsed_;
    result.push_back(true);
    broadcast_notice("Rift reward selected.", {255, 225, 80});
  }
  return result;
}
std::string Sessions::rift_receipt(const std::string& identity) const {
  for (const auto& [account, player] : rift_players_)
    if (player.identity == identity) return player.receipt;
  return {};
}
bool Sessions::acknowledge_rift_receipt(const std::string& identity) {
  for (auto& [account, player] : rift_players_) {
    if (player.identity == identity && !player.receipt.empty()) {
      player.receipt_ack = true;
      return true;
    }
  }
  return false;
}
bool Sessions::rift_shutdown_ready() const {
  if (!rift_mode() || !rift_started_ || !rift_ended_) return false;
  return rift_ended_at_ >= 0 && rift_elapsed_ >= rift_ended_at_ + 3.0;
}
namespace {
bool rift_ci_eq(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    const auto ca = static_cast<unsigned char>(a[i]);
    const auto cb = static_cast<unsigned char>(b[i]);
    const auto la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32) : ca;
    const auto lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32) : cb;
    if (la != lb) return false;
  }
  return true;
}
bool rift_target_matches(std::string_view target, const std::string& public_id,
                         const std::string& name) {
  if (target == "*") return true;
  if (target == public_id) return true;
  if (rift_ci_eq(target, name)) return true;
  if (!target.empty() && name.ends_with("#" + std::string(target))) return true;
  return false;
}
}
std::string Sessions::rift_admin_state_json() const {
  std::string out = "{\"started\":";
  out += rift_started_ ? "true" : "false";
  out += ",\"ended\":";
  out += rift_ended_ ? "true" : "false";
  out += ",\"elapsedSeconds\":" + std::to_string(rift_elapsed_);
  out += ",\"durationSeconds\":" + std::to_string(limits::rift_duration_seconds);
  const auto rem = rift_ended_ ? 0u : remaining_rift_seconds(rift_elapsed_);
  out += ",\"remainingSeconds\":" + std::to_string(rem);
  out += ",\"maps\":[";
  bool first_map = true;
  if (router_) {
    for (const auto& [id, resource] : router_->maps()) {
      (void)resource;
      if (!first_map) out += ",";
      first_map = false;
      out += core::quote_json(id);
    }
  }
  out += "],\"players\":[";
  bool first_player = true;
  for (const auto& [account, participant] : rift_players_) {
    if (!first_player) out += ",";
    first_player = false;
    const auto current = by_identity_.find(participant.identity);
    const auto state = current == by_identity_.end() ? nullptr : current->second.lock();
    auto* instance = router_ ? router_->world_for(account) : nullptr;
    const auto* player = instance ? instance->players().find_account(account) : nullptr;
    const bool alive = player && player->phase == sim::PlayerPhase::alive;
    const auto name = guests_.name(participant.identity);
    const auto pub_id = store::public_account_id(participant.identity);
    const auto map_id = (state && state->world) ? state->world->map().map_id()
                        : (instance ? instance->map().map_id() : std::string{});
    const auto slots = guests_.equipment_slots(participant.identity);
    const auto score = guests_.experience(participant.identity);
    out += "{\"id\":" + core::quote_json(pub_id);
    out += ",\"name\":" + core::quote_json(name);
    out += ",\"map\":" + core::quote_json(map_id);
    out += ",\"alive\":" + std::string(alive ? "true" : "false");
    out += ",\"left\":" + std::string(participant.left ? "true" : "false");
    out += ",\"winner\":" + std::string(participant.winner ? "true" : "false");
    out += ",\"score\":" + std::to_string(score);
    out += ",\"slots\":" + std::to_string(slots);
    out += ",\"equipment\":[";
    const auto eq = guests_.equipment(participant.identity);
    for (std::size_t i = 0; i < eq.size(); ++i) {
      if (i) out += ",";
      out += "{\"slot\":" + std::to_string(eq[i].slot) +
             ",\"type\":" + std::to_string(eq[i].type) +
             ",\"rarity\":" + std::to_string(eq[i].rarity) + "}";
    }
    out += "]}";
  }
  const auto [s_min, s_biome] = guests_.rift_starting_config();
  const auto [s_slots, s_eq] = guests_.rift_starting_loadout();
  out += "],\"startMinutes\":" + std::to_string(s_min) +
         ",\"startBiome\":" + core::quote_json(s_biome) +
         ",\"startingShield\":" + std::to_string(guests_.rift_starting_shield()) +
         ",\"spawnImmunitySeconds\":" + std::to_string(guests_.rift_starting_immunity()) +
         ",\"startingSlots\":" + std::to_string(s_slots) + ",\"startingLoadout\":[";
  for (std::size_t i = 0; i < s_eq.size(); ++i) {
    if (i) out += ",";
    out += "{\"slot\":" + std::to_string(s_eq[i].slot) +
           ",\"type\":" + std::to_string(s_eq[i].type) +
           ",\"rarity\":" + std::to_string(s_eq[i].rarity) + "}";
  }
  out += "]}";
  return out;
}
bool Sessions::rift_admin_set_remaining(double remaining_seconds) {
  if (!rift_mode() || rift_ended_ || !std::isfinite(remaining_seconds)) return false;
  const double duration = static_cast<double>(limits::rift_duration_seconds);
  const double clamped = std::clamp(remaining_seconds, 0.0, duration);
  rift_elapsed_ = duration - clamped;
  const auto minute = static_cast<unsigned>(std::ceil(clamped / 60.0));
  rift_ending_notice_ = minute <= 5 ? minute : 0u;
  if (router_) {
    for (const auto& [route, instance] : router_->worlds()) {
      (void)route;
      instance->set_rift_elapsed(rift_elapsed_);
    }
  }
  const auto left = remaining_rift_seconds(rift_elapsed_);
  for (const auto& [account, participant] : rift_players_) {
    (void)account;
    const auto current = by_identity_.find(participant.identity);
    if (current != by_identity_.end()) {
      if (const auto state = current->second.lock()) {
        state->rift_seconds = rift_elapsed_;
        state->rift_time_left = left;
      }
    }
  }
  return true;
}
bool Sessions::rift_admin_set_loadout(const std::string& target,
                                      const std::vector<store::EquipmentEntry>& items) {
  if (!rift_mode()) return false;
  bool any = false;
  for (const auto& [account, participant] : rift_players_) {
    const auto pub_id = store::public_account_id(participant.identity);
    const auto name = guests_.name(participant.identity);
    if (!rift_target_matches(target, pub_id, name)) continue;
    if (!guests_.rift_set_loadout(participant.identity, items)) continue;
    any = true;
    const auto current = by_identity_.find(participant.identity);
    const auto state = current == by_identity_.end() ? nullptr : current->second.lock();
    if (state) {
      state->equipment = {};
      for (const auto& item : guests_.equipment(state->identity)) {
        state->equipment.at(item.slot) = {item.type, static_cast<std::uint8_t>(item.rarity)};
      }
      if (state->world) {
        state->world->set_rift_slots(account, guests_.equipment_slots(participant.identity));
        state->world->enqueue_loadout(account, world_loadout(state->equipment));
      }
      refresh_admin_profile(participant.identity);
    }
  }
  return any;
}
bool Sessions::rift_admin_move_player(const std::string& target, const std::string& map_id) {
  if (!rift_mode() || !router_ || !map_id.starts_with("br/")) return false;
  if (!router_->maps().contains(map_id)) return false;
  bool any = false;
  for (const auto& [account, participant] : rift_players_) {
    if (participant.left) continue;
    const auto pub_id = store::public_account_id(participant.identity);
    const auto name = guests_.name(participant.identity);
    if (!rift_target_matches(target, pub_id, name)) continue;
    const auto current = by_identity_.find(participant.identity);
    const auto state = current == by_identity_.end() ? nullptr : current->second.lock();
    if (!state || state->connections.empty() || !state->playing) continue;
    if (!router_->rift_move(account, core::ConnectionId(state->control_connection), map_id))
      continue;
    any = true;
    auto* dest = router_->world_for(account);
    if (dest) {
      dest->set_rift_elapsed(rift_elapsed_);
    }
  }
  return any;
}
bool Sessions::rift_admin_set_starting_loadout(
    const std::vector<store::EquipmentEntry>& items) {
  if (!rift_mode()) return false;
  return guests_.rift_set_starting_loadout(items);
}
bool Sessions::rift_admin_set_starting_shield(double value) {
  if (!rift_mode()) return false;
  if (!guests_.rift_set_starting_shield(value)) return false;
  if (router_) {
    for (const auto& [route, instance] : router_->worlds()) {
      (void)route;
      instance->set_rift_starting_shield(value);
    }
  }
  return true;
}
bool Sessions::rift_admin_set_starting_config(std::optional<double> minutes,
                                                const std::optional<std::string>& biome) {
  if (!rift_mode()) return false;
  if (biome && router_ && !router_->maps().contains(*biome)) return false;
  if (!guests_.rift_set_starting_config(minutes, biome)) return false;
  if (!rift_started_ && minutes) {
    const double dur = static_cast<double>(limits::rift_duration_seconds);
    rift_start_elapsed_ = std::clamp(dur - (*minutes) * 60.0, 0.0, dur);
    rift_elapsed_ = rift_start_elapsed_;
    if (router_) {
      for (const auto& [route, instance] : router_->worlds()) {
        (void)route;
        instance->set_rift_elapsed(rift_elapsed_);
      }
    }
  }
  return true;
}
std::size_t Sessions::rift_admin_broadcast(std::string_view message,
                                           std::array<std::uint8_t, 3> color) {
  if (!rift_mode()) return 0;
  return broadcast_notice(message, color);
}
bool Sessions::rift_admin_set_starting_immunity(double seconds) {
  if (!rift_mode()) return false;
  if (!guests_.rift_set_starting_immunity(seconds)) return false;
  if (router_) {
    for (const auto& [route, instance] : router_->worlds()) {
      (void)route;
      instance->set_rift_spawn_immunity(seconds);
    }
  }
  return true;
}
bool Sessions::rift_admin_end(const std::string& winner_target) {
  if (!rift_mode() || rift_ended_) return false;
  std::optional<core::AccountId> winner;
  if (!winner_target.empty()) {
    for (const auto& [account, participant] : rift_players_) {
      if (rift_target_matches(winner_target, store::public_account_id(participant.identity),
                              guests_.name(participant.identity))) {
        winner = account;
        break;
      }
    }
  } else {
    std::int64_t best = -1;
    for (const auto& [account, participant] : rift_players_) {
      if (participant.left) continue;
      auto* instance = router_ ? router_->world_for(account) : nullptr;
      const auto* player = instance ? instance->players().find_account(account) : nullptr;
      if (!player || player->phase != sim::PlayerPhase::alive) continue;
      const auto score = guests_.experience(participant.identity);
      if (score > best) {
        best = score;
        winner = account;
      }
    }
  }
  rift_started_ = true;
  end_rift(winner);
  return true;
}
}  // namespace florr::app
