#include "world/world_instance.hpp"

#include "world/combat_math.hpp"

#include <algorithm>
#include <limits>

namespace florr::world {

namespace {
bool is_termite_resident(Mob mob) {
  return mob == Mob::termite_baby || mob == Mob::termite_worker || mob == Mob::termite_soldier ||
         mob == Mob::termite_overmind;
}
}  // namespace

bool WorldInstance::has_living_wild_termite() const {
  for (const auto& [id, value] : profiles_) {
    (void)id;
    if (value.kind == EntityKind::mob && !value.owner.valid() && value.health > 0 &&
        is_termite_resident(value.mob)) {
      return true;
    }
  }
  return false;
}

bool WorldInstance::populate_termite_mound(Rarity rarity) {
  if (!map_->map_id().starts_with("ant_hole") || store_.size() != 0) {
    return false;
  }
  const auto* index = &live_index();
  const auto& bounds = map_->playable_region();
  const double max_interior_radius =
      behavior(Mob::termite_mound).mechanic("interiorOvermindMaxRadius", 720);
  // LOCAL: allow full-size Super Termite Overmind
  const auto try_place_radius = [&](Mob kind, Rarity tier, double radius) {
    for (unsigned attempt = 0; attempt < limits::spawn_random_attempts; ++attempt) {
      const core::Vec2 point{
          bounds.min_x + rng_.unit(core::RngStream::ecology) * (bounds.max_x - bounds.min_x),
          bounds.min_y + rng_.unit(core::RngStream::ecology) * (bounds.max_y - bounds.min_y)};
      if (position_available(point, radius, {}, index)) {
        return spawn_mob_with_radius(kind, tier, point, radius);
      }
    }
    const double stride = map_->tile_size() / limits::termite_grid_stride_divisor;
    for (double y = bounds.min_y + radius; y < bounds.max_y - radius; y += stride) {
      for (double x = bounds.min_x + radius; x < bounds.max_x - radius; x += stride) {
        if (position_available({x, y}, radius, {}, index)) {
          return spawn_mob_with_radius(kind, tier, {x, y}, radius);
        }
      }
    }
    return core::EntityId{};
  };
  const auto place = [&](Mob kind, Rarity tier) {
    const double full_radius = sample_mob_radius(kind, tier);
    if (const auto entity = try_place_radius(kind, tier, full_radius); entity.valid()) {
      return entity;
    }
    // If a chamber is too narrow for full 13x Super+ Overmind size, step down
    // to the largest radius that fits (down to the configured interior cap).
    if (full_radius > max_interior_radius) {
      for (double scale = 0.9; scale >= 0.5; scale -= 0.1) {
        const double candidate = std::max(max_interior_radius, full_radius * scale);
        if (const auto entity = try_place_radius(kind, tier, candidate); entity.valid()) {
          return entity;
        }
        if (candidate <= max_interior_radius + 1e-6) break;
      }
    }
    return core::EntityId{};
  };
  const std::array population{std::pair{Mob::termite_overmind, 1},
                              std::pair{Mob::termite_soldier, 26},
                              std::pair{Mob::termite_worker, 8}, std::pair{Mob::termite_baby, 5}};
  std::vector<core::EntityId> spawned;
  for (const auto& [kind, count] : population) {
    for (int number = 0; number < count; ++number) {
      // Jungle proves mixed tiers below the mound's tier; their distribution
      // is unrecovered. Only the Overmind is guaranteed to match its mound.
      // LOCAL: Super+ spawner minion distribution (v3)
      auto tier = kind == Mob::termite_overmind ? rarity : std::min(rarity, Rarity::ultra);
      if (kind != Mob::termite_overmind && tier != Rarity::common) {
        const double roll = rng_.unit(core::RngStream::ecology);
        const int base_tier = static_cast<int>(client_rarity(tier));
        if (tier == Rarity::unusual) {
          if (roll < 0.5) tier = *rarity_from_client(std::max(0, base_tier - 1));
        } else if (roll < 0.75) {
          tier = *rarity_from_client(std::max(0, base_tier - (roll < 0.05 ? 2 : 1)));
        }
      }
      const auto entity = place(kind, tier);
      if (!entity.valid()) {
        for (const auto previous : spawned) {
          erase_entity(previous);
        }
        return false;
      }
      spawned.push_back(entity);
    }
  }
  if (rng_.unit(core::RngStream::ecology) < 0.1) {
    const auto digger = place(Mob::digger, rarity);
    if (digger.valid()) spawned.push_back(digger);
  }
  // A failed placement above rolls back the entire interior.
  for (const auto entity : spawned) {
    const auto& resident = profiles_.at(entity);
    announce_spawn(resident.mob, resident.rarity);
  }
  return true;
}

std::optional<core::Vec2> WorldInstance::termite_mound_landing(core::AccountId account) {
  const auto& bounds = map_->playable_region();
  for (unsigned attempt = 0; attempt < limits::transfer_random_attempts; ++attempt) {
    const core::Vec2 point{
        bounds.min_x + rng_.unit(core::RngStream::ecology) * (bounds.max_x - bounds.min_x),
        bounds.min_y + rng_.unit(core::RngStream::ecology) * (bounds.max_y - bounds.min_y)};
    if (const auto landing = available_transfer_point(account, point)) {
      return landing;
    }
  }
  return available_transfer_point(account, spawn_point());
}

bool WorldInstance::evacuate_termite_mound(
    WorldInstance& destination, core::Vec2 position,
    const std::map<core::LifeId, core::LifeId>& returned_lives) {
  const auto remap_life = [&](core::LifeId life) {
    const auto found = returned_lives.find(life);
    return found != returned_lives.end() ? found->second : life;
  };
  const auto remap_time = [&](double time) {
    return time > elapsed_ ? destination.elapsed_ + time - elapsed_ : 0.0;
  };
  bool pending{};
  std::vector<core::EntityId> wild_mobs;
  wild_mobs.reserve(store_.size());
  for (const auto& [id, value] : profiles_) {
    if (value.kind == EntityKind::mob && !value.owner.valid()) {
      wild_mobs.push_back(id);
    }
  }
  double failed_mob_radius = std::numeric_limits<double>::infinity();
  for (const auto id : wild_mobs) {
    const auto* original = profile(id);
    if (!original || original->kind != EntityKind::mob || original->owner.valid()) {
      continue;
    }
    const double required_radius =
        radius_for_rarity(mob_definition(original->mob).simulation_radius_max, original->rarity);
    if (required_radius >= failed_mob_radius - 1e-9) {
      pending = true;
      continue;
    }
    const auto spawned = destination.spawn_mob_near(original->mob, original->rarity, position);
    if (!spawned.valid()) {
      failed_mob_radius = std::min(failed_mob_radius, required_radius);
      pending = true;
      continue;
    }
    auto* target = destination.profile(spawned);
    target->health = std::min(original->health, target->max_health);
    target->digger_owner = original->digger_owner;
    target->digger_owner_life = remap_life(original->digger_owner_life);
    target->corrupted_digger = original->corrupted_digger;
    target->status = original->status;
    auto& status = target->status;
    status.poison_until = remap_time(status.poison_until);
    status.poison_life = remap_life(status.poison_life);
    for (auto& effect : status.poison_effects) {
      effect.until = remap_time(effect.until);
      effect.life = remap_life(effect.life);
    }
    status.slow_until = remap_time(status.slow_until);
    status.armor_debuff_until = remap_time(status.armor_debuff_until);
    for (auto& effect : status.armor_debuffs) {
      effect.until = remap_time(effect.until);
    }
    status.heal_reduction_until = remap_time(status.heal_reduction_until);
    for (auto& effect : status.healing_debuffs) {
      effect.second = remap_time(effect.second);
    }
    status.undead_until = remap_time(status.undead_until);
    status.invulnerable_until = remap_time(status.invulnerable_until);
    status.second_chance_until = remap_time(status.second_chance_until);
    status.shock_until = remap_time(status.shock_until);
    status.burrow_until = remap_time(status.burrow_until);
    status.corrupted_until = remap_time(status.corrupted_until);
    status.uranium_radiation_until = remap_time(status.uranium_radiation_until);
    status.barrel_radiation_until = remap_time(status.barrel_radiation_until);
    status.monstera_heal_until = remap_time(status.monstera_heal_until);
    status.web_slow_factor = 1;
    if (const auto found = contributions_.find(id); found != contributions_.end()) {
      destination.contributions_[spawned] = found->second;
    }
    if (const auto found = super_damage_.find(id); found != super_damage_.end()) {
      destination.super_damage_[spawned] = std::move(found->second);
    }
    erase_entity(id);
  }
  const auto drops = drops_;
  bool drop_space_blocked{};
  for (const auto& drop : drops) {
    const auto* original = profile(drop.entity);
    if (!original || (original->lifetime > 0 && original->lifetime <= elapsed_)) {
      erase_entity(drop.entity);
      continue;
    }
    if (drop_space_blocked || destination.drops_.size() >= maximum_drops ||
        destination.store_.size() >= maximum_entities) {
      pending = true;
      continue;
    }
    const auto point =
        destination.free_near(position, 35, {}, &destination.live_index());
    if (!point) {
      // Every remaining drop shares the exact same target center and radius;
      // stop immediately instead of repeating thousands of blocked probes.
      drop_space_blocked = true;
      pending = true;
      continue;
    }
    const auto spawned = destination.spawn_drop(
        drop.kind, drop.rarity, *point, drop.owner, drop.count);
    // A pending pickup may already reference this key; moving it must not mint
    // a second economy operation.
    destination.drops_.back().key = drop.key;
    destination.profile(spawned)->lifetime = remap_time(original->lifetime);
    erase_entity(drop.entity);
  }
  return !pending;
}

void WorldInstance::credit_diggers(const std::map<core::AccountId, double>& contributions) {
  core::AccountId top_owner;
  double best_score = -1;
  for (const auto& [account, contribution] : contributions) {
    if (account.valid() && contribution > best_score) {
      best_score = contribution;
      top_owner = account;
    }
  }
  for (auto& [id, value] : profiles_) {
    if (value.kind != EntityKind::mob || value.mob != Mob::digger || value.health <= 0) {
      continue;
    }
    if (!value.digger_owner.valid() && top_owner.valid()) {
      value.digger_owner = top_owner;
    }
    for (const auto& [account, contribution] : contributions) {
      if (contribution > 0) {
        contributions_[id][account] = std::max(contributions_[id][account], contribution);
      }
    }
  }
}

void WorldInstance::complete_termite_mound(core::EntityId mound,
                                           const std::map<core::AccountId, double>& contributions) {
  auto* value = profile(mound);
  if (!value || value->mob != Mob::termite_mound || value->health <= 0) {
    return;
  }
  contributions_[mound] = contributions;
  value->health = 0;
  record(event::TermiteMoundCleared{}, mound, {}, store_.find(mound)->position);
  settle_deaths();
}

// LOCAL: worm swallow interior map
bool WorldInstance::populate_worm_interior(Rarity rarity, double worm_health,
                                           double worm_max_health, double fallback_poison_dps) {
  if (map_->map_id() != "worm" || store_.size() != 0) {
    return false;
  }
  worm_poison_dps_ = std::max(
      0.0, rarity_attribute(mob_definition(Mob::worm).rarities[rarity],
                            "poison_per_second", fallback_poison_dps));
  worm_synced_health_ = std::max(0.0, worm_health);
  worm_guts_ids_.clear();
  worm_guts_last_contributions_.clear();
  const auto* index = &live_index();
  const auto& bounds = map_->playable_region();
  const auto& guts_def = mob_definition(Mob::worm_guts);
  const auto& guts_rules = guts_def.rarities[rarity];
  const auto spawn_gut = [&](core::Vec2 point, double radius) {
    if (guts_rules) {
      return spawn_mob_with_radius(Mob::worm_guts, rarity, point, radius);
    }
    // Mob::worm_guts is name-only in the frozen catalog export (all rarities missing).
    // Spawn it directly and apply the wiki stats (Super 10935/583, Eternal/Unique 32805/583).
    const auto gut = spawn_mob(Mob::worm_guts, point, radius, std::max(1.0, worm_max_health));
    auto& value = profiles_.at(gut);
    value.rarity = rarity;
    value.damage = rarity >= Rarity::eternal ? 32805.0 : 10935.0;
    value.armor = 583.0;
    return gut;
  };
  const auto place = [&](double radius) {
    for (unsigned attempt = 0; attempt < limits::spawn_random_attempts; ++attempt) {
      const core::Vec2 point{
          bounds.min_x + rng_.unit(core::RngStream::ecology) * (bounds.max_x - bounds.min_x),
          bounds.min_y + rng_.unit(core::RngStream::ecology) * (bounds.max_y - bounds.min_y)};
      if (position_available(point, radius, {}, index)) {
        return spawn_gut(point, radius);
      }
    }
    const double stride = map_->tile_size() / limits::termite_grid_stride_divisor;
    for (double y = bounds.min_y + radius; y < bounds.max_y - radius; y += stride) {
      for (double x = bounds.min_x + radius; x < bounds.max_x - radius; x += stride) {
        if (position_available({x, y}, radius, {}, index)) {
          return spawn_gut(core::Vec2{x, y}, radius);
        }
      }
    }
    return core::EntityId{};
  };
  // Catalog radius for worm_guts is a placeholder (30.0 name-only); halve it to fit the worm interior.
  const double gut_radius =
      (guts_rules ? sample_mob_radius(Mob::worm_guts, rarity)
                  : radius_for_rarity(guts_def.simulation_radius, rarity)) * 0.5;
  constexpr int gut_count = 3;
  for (int i = 0; i < gut_count; ++i) {
    const auto gut = place(gut_radius);
    if (!gut.valid()) {
      for (const auto previous : worm_guts_ids_) erase_entity(previous);
      worm_guts_ids_.clear();
      return false;
    }
    if (auto* value = profile(gut)) {
      value->max_health = std::max(1.0, worm_max_health);
      value->health = std::clamp(worm_health, 1.0, value->max_health);
    }
    worm_guts_ids_.push_back(gut);
  }
  return !worm_guts_ids_.empty();
}

std::optional<core::Vec2> WorldInstance::worm_interior_landing(core::AccountId account) {
  const auto& bounds = map_->playable_region();
  for (unsigned attempt = 0; attempt < limits::transfer_random_attempts; ++attempt) {
    const core::Vec2 point{
        bounds.min_x + rng_.unit(core::RngStream::ecology) * (bounds.max_x - bounds.min_x),
        bounds.min_y + rng_.unit(core::RngStream::ecology) * (bounds.max_y - bounds.min_y)};
    if (const auto landing = available_transfer_point(account, point)) {
      return landing;
    }
  }
  return available_transfer_point(account, spawn_point());
}

double WorldInstance::take_worm_guts_damage(
    std::map<core::AccountId, double>& contribution_deltas) {
  double lost = 0.0;
  for (const auto gut : worm_guts_ids_) {
    const auto* value = profile(gut);
    const double current = (value && value->health > 0) ? value->health : 0.0;
    if (current < worm_synced_health_) {
      lost += worm_synced_health_ - current;
    }
    if (const auto found = contributions_.find(gut); found != contributions_.end()) {
      auto& prev = worm_guts_last_contributions_[gut];
      for (const auto& [account, total] : found->second) {
        const double delta = total - prev[account];
        if (delta > 0 && account.valid()) {
          contribution_deltas[account] += delta;
        }
        prev[account] = total;
      }
    }
  }
  return lost;
}

void WorldInstance::sync_worm_guts_health(double health) {
  worm_synced_health_ = std::max(0.0, health);
  for (const auto gut : worm_guts_ids_) {
    if (auto* value = profile(gut)) {
      value->health = std::clamp(worm_synced_health_, 0.0, value->max_health);
    }
  }
}

void WorldInstance::apply_worm_guts_damage(
    core::EntityId worm, double damage,
    const std::map<core::AccountId, double>& contribution_deltas) {
  auto* value = profile(worm);
  if (!value || value->mob != Mob::worm || value->health <= 0) {
    return;
  }
  for (const auto& [account, delta] : contribution_deltas) {
    if (account.valid() && delta > 0) {
      contributions_[worm][account] += delta;
      if (value->rarity >= Rarity::super && !value->owner.valid()) {
        super_damage_[worm][owner_account(account)] += delta;
      }
    }
  }
  if (damage > 0) {
    value->health = std::max(0.0, value->health - damage);
    if (value->health <= 0) {
      settle_deaths();
    }
  }
}

}  // namespace florr::world
