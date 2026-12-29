#include "world/world_instance.hpp"

#include "world/mobs/targets.hpp"
#include "world/combat/damage.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace florr::world {

namespace {
// LOCAL: wiki specifies losing sight and eventual Honey immunity, without
// durations. Retain a six-second sight grace and 15s cumulative Honey exposure.
constexpr double local_honey_immunity_exposure_seconds = 15.0;
constexpr double fallback_aggro_radius = 550;
// LOCAL: periodic mob aggro switching (v3)
constexpr double local_aggro_switch_min_seconds = 8.0;
constexpr double local_aggro_switch_max_seconds = 15.0;
constexpr double local_aggro_switch_retry_seconds = 0.25;

struct AggroSwitchState {
  std::uint32_t generation = 0;
  core::EntityId target{};
  double started_at = 0.0;
  double switch_at = 0.0;
  bool was_underground = true;
};

std::mutex& aggro_switch_mutex() {
  static std::mutex mutex;
  return mutex;
}

std::unordered_map<const WorldInstance*, std::unordered_map<std::uint32_t, AggroSwitchState>>&
aggro_switch_tables() {
  static std::unordered_map<const WorldInstance*, std::unordered_map<std::uint32_t, AggroSwitchState>>
      tables;
  return tables;
}

double aggro_radius(const EntityProfile& mob, const MobBehavior& value) {
  // LOCAL: Worm Fire-Ant-Soldier aggro range
  if (mob.mob == Mob::worm) {
    return 800.0 + mob.radius * 25.0;
  }
  static constexpr std::array<MobParameters::Key, rarity_count> rarity_keys{
      "aggroRadiusRarity0", "aggroRadiusRarity1", "aggroRadiusRarity2", "aggroRadiusRarity3",
      "aggroRadiusRarity4", "aggroRadiusRarity5", "aggroRadiusRarity6", "aggroRadiusRarity7",
      "aggroRadiusRarity8", "aggroRadiusRarity9"};
  const double fallback = mob.aggro_radius > 0 ? mob.aggro_radius : fallback_aggro_radius;
  double radius = value.mechanic("aggroRadius", fallback);
  radius += mob.radius * value.mechanic("aggroRadiusPerRadius", 0);
  radius *= value.mechanic("aggroRadiusScale", 1.0);
  radius *= std::pow(value.mechanic("aggroRadiusRarityScale", 1.0), client_rarity(mob.rarity));
  return value.mechanic(rarity_keys.at(client_rarity(mob.rarity)), radius);
}

// LOCAL: mob-clearance line of sight
bool mob_line_of_sight(const GardenMap& map, core::Vec2 from, core::Vec2 to, double mob_radius) {
  if (!map.has_line_of_sight(from, to)) {
    return false;
  }
  const auto delta = to - from;
  const double distance = delta.length();
  const double clear = std::max(0.0, GardenMap::mob_wall_radius(mob_radius) - 2.0);
  if (!(distance > 0) || !(clear > 0)) {
    return true;
  }
  const double step = std::max(25.0, distance / 48.0);
  if (distance <= 2.0 * step) {
    return !map.mob_blocked(from + delta * 0.5, clear);
  }
  for (double d = step; d + 0.5 * step < distance; d += step) {
    if (map.mob_blocked(from + delta * (d / distance), clear)) {
      return false;
    }
  }
  return true;
}

// LOCAL: skip underground and prop targets for Gambler
bool valid_gambler_mob_target(Mob kind) {
  switch (kind) {
    case Mob::rock:
    case Mob::cactus:
    case Mob::bush:
    case Mob::sponge:
    case Mob::tomb:
    case Mob::fire_ant_burrow:
    case Mob::ant_hole:
    case Mob::bubble:
    case Mob::barrel:
    case Mob::garbage:
    case Mob::worm_guts:
      return false;
    default:
      return true;
  }
}

bool seeks_target(const EntityProfile& mob, const MobBehavior& value, const MobBrain& brain) {
  return mob.corrupted_digger || value.aggro == MobAggro::aggressive || brain.aggro ||
         (value.mechanics.contains("sightAggroMinRarity") &&
          client_rarity(mob.rarity) >= value.mechanic("sightAggroMinRarity")) ||
         (value.aggro == MobAggro::passive && brain.provoked);
}
}  // namespace

bool WorldInstance::aggro_protected(const EntityProfile& target) const {
  if (target.kind == EntityKind::petal && target.petal == Petal::honey && !target.orbit) {
    return false;
  }
  const auto* flower = &target;
  if (target.kind != EntityKind::player) {
    const auto* owner = target.owner.valid() ? players_.find_life(target.owner_life) : nullptr;
    flower = owner && owner->account == target.owner ? profile(owner->body) : nullptr;
  }
  return flower && elapsed_ + 1e-9 < flower->status.invulnerable_until;
}

bool WorldInstance::provoke_target(MobBrain& brain, core::EntityId mob, core::EntityId attacker) {
  // Let target selection handle disengagement. A different attacker cannot
  // steal a lock or refresh the current target's memory.
  if (brain.target.valid() && brain.target != attacker) return false;
  const auto* body = store_.find(mob);
  const auto* mob_profile = profile(mob);
  const auto* target = store_.find(attacker);
  const auto* target_profile = profile(attacker);
  if (!body || !mob_profile || !target || !target_profile || aggro_protected(*target_profile) ||
      (mob_profile->kind == EntityKind::mob && mob_profile->invisible &&
       target_profile->owner.valid() && !can_see_ghost(target_profile->owner, *mob_profile)) ||
      !mob_line_of_sight(*map_, body->position, target->position, mob_profile->radius)) {
    return false;
  }
  brain.target = attacker;
  brain.aggro = brain.provoked = true;
  brain.memory_until = elapsed_ + aggro_memory_seconds;
  return true;
}

void WorldInstance::collect_mob_targets(MobTargets& candidates) {
  candidates.lod_views.reserve(players_.present().size());
  candidates.player_targets.reserve(players_.present().size());
  for (const auto& [account, player] : players_.present()) {
    (void)account;
    if (player.phase != sim::PlayerPhase::alive && player.phase != sim::PlayerPhase::dead) {
      continue;
    }
    const auto* body = store_.find(player.body);
    if (!body) {
      continue;
    }
    const auto stats = player_stats(body->life);
    const auto half_extents = player_view_extents(stats.vision_delta, player.camera_zoom);
    const auto bounds = [&](double scale) {
      const auto min = body->position - half_extents * scale;
      const auto max = body->position + half_extents * scale;
      return core::Aabb{min.x, min.y, max.x, max.y};
    };
    candidates.lod_views.push_back({bounds(1.0), bounds(1.25), bounds(2.5)});
    if (const auto* flower = profile(player.body);
        player.phase == sim::PlayerPhase::alive && body->alive && flower) {
      candidates.player_targets.push_back({body, flower, stats.aggro_multiplier});
    }
  }
  // Small groups fit in a short contiguous scan. Index larger groups once
  // per step by their outer rectangles, keeping the inner test exact.
  if (candidates.lod_views.size() > 8) {
    auto& grid = candidates.lod_grid.emplace(map_->bounds());
    for (std::uint32_t i = 0; i < candidates.lod_views.size(); ++i) {
      grid.insert(i, candidates.lod_views[i].half_rate);
    }
  }
  // Flowers do not move during the AI pass. The attraction pass has finished
  // with this scratch grid; the contact pass will repopulate it after movement.
  if (candidates.player_targets.size() >= 32) {
    snapshot_grid_.clear();
    for (std::uint32_t i = 0; i < candidates.player_targets.size(); ++i) {
      const auto& player = candidates.player_targets[i];
      snapshot_grid_.insert(i, core::aabb_around(player.body->position, 0));
      candidates.indexed_visibility = std::max(candidates.indexed_visibility, player.visibility);
    }
  }
  bool has_mecha_flower = false;
  for (const auto& [entity, candidate] : profiles_) {
    has_mecha_flower |= candidate.mob == Mob::mecha_flower;
    if (candidate.kind == EntityKind::mob && is_friendly_body(candidate)) {
      candidates.summoned_targets.push_back(entity);
    }
    if (candidate.kind == EntityKind::petal && candidate.petal == Petal::honey &&
        !candidate.orbit) {
      candidates.honey_targets.push_back(entity);
    }
  }
  // Membership is frozen, positions are live. A recycled slot must not inherit
  // the eligibility of a retired target during this same AI pass.
  if (candidates.summoned_targets.size() > 16) {
    candidates.summon_generations.resize(profiles_.slot_count());
    for (const auto id : candidates.summoned_targets) {
      candidates.summon_generations[id.slot] = id.generation;
    }
  }
  if (has_mecha_flower) {
    for (const auto& [id, candidate] : profiles_) {
      if (is_mecha_mob(candidate.mob) || !candidates.interactions.combat_mob(candidate)) continue;
      if (candidates.non_mecha_generations.empty()) {
        candidates.non_mecha_generations.resize(profiles_.slot_count());
      }
      candidates.non_mecha_generations[id.slot] = id.generation;
    }
  }
}

bool WorldInstance::MobTargets::visible(const sim::Body& body, const EntityProfile& mob,
                                        bool friendly, const sim::Body& other,
                                        const EntityProfile& candidate) const {
  if (world.aggro_protected(candidate)) return false;
  if (candidate.invisible &&
      (candidate.kind != EntityKind::mob || !friendly || !world.can_see_ghost(mob.owner, candidate))) {
    return false;
  }
  if (mob.kind == EntityKind::mob && mob.invisible && candidate.owner.valid() &&
      !world.can_see_ghost(candidate.owner, mob)) {
    return false;
  }
  if (mob.mob == Mob::mecha_flower && candidate.kind == EntityKind::mob &&
      is_mecha_mob(candidate.mob)) {
    return false;
  }
  if (candidate.kind == EntityKind::mob && world.mob_underground(other.id)) {
    return false;
  }
  if (candidate.kind == EntityKind::player &&
      candidate.status.burrow_until > world.elapsed_) {
    return false;
  }
  if (world.map_->shortcut(other.position) || world.map_->petals_disabled(other.position)) {
    return false;
  }
  // Sewers Fly 45089875 loses alert at a corner even inside retention range.
  return mob_line_of_sight(*world.map_, body.position, other.position, mob.radius);
}

WorldInstance::MobTargets::PlayerMatch WorldInstance::MobTargets::nearest_player(
    const sim::Body& body, const EntityProfile& mob, double radius, double padding) const {
  PlayerMatch best;
  const auto consider = [&](const PlayerTarget& player) {
    const auto& target = *player.profile;
    const auto offset = player.body->position - body.position;
    const auto extra = target.radius * padding;
    const auto limit = std::min(radius * player.visibility, best.distance) + extra;
    if (std::abs(offset.x) > limit || std::abs(offset.y) > limit) return;
    const double distance = offset.length() - extra;
    // Grid traversal is unordered. Break ties by the original account order.
    if (distance >= radius * player.visibility || distance > best.distance ||
        (distance == best.distance && best.player && &player >= best.player)) return;
    if (!player.body->alive || target.health <= 0 ||
        !visible(body, mob, false, *player.body, target)) return;
    best = {&player, distance};
  };
  if (indexed_visibility > 0 && padding == 0) {
    world.snapshot_grid_.for_each(core::aabb_around(body.position, radius * indexed_visibility),
                                  [&](std::uint32_t i) { consider(player_targets[i]); });
  } else {
    for (const auto& player : player_targets) consider(player);
  }
  return best;
}

void WorldInstance::MobTargets::prepare_sight(const TickTasks& tasks) {
  if (!tasks.dispatch || !lod_grid || world.mob_brains_.slot_count() < 512) return;
  // Only flowers are stationary throughout AI. Summons, Honey and existing
  // locks are resolved live. A moved or recycled mob misses sample() on use.
  samples.resize(world.mob_brains_.slot_count());
  tasks.for_each(samples.size(), 128, [&](std::size_t slot) {
    const auto* body = world.store_.find_slot(slot);
    const auto* brain = body ? world.mob_brains_.find(body->id) : nullptr;
    if (!brain || !body->alive) return;
    auto& result = samples[slot];
    result.position = body->position;
    result.generation = body->id.generation;
    result.due = lod_due(body->position, body->id.slot, world.tick_);
    if (!result.due || player_targets.empty() || brain->target.valid() || brain->segment_index ||
        !brain->behavior) return;
    const auto* mob = world.profile(body->id);
    const auto& value = *brain->behavior;
    if (!mob || mob->health <= 0 || InteractionRules::uses_summon_ai(*mob, value) ||
        !seeks_target(*mob, value, *brain)) return;
    result.match = nearest_player(*body, *mob, aggro_radius(*mob, value),
                                  value.mechanic("aggroIncludesTargetRadius", 0));
    result.searched = true;
  });
}

const sim::Body* WorldInstance::select_mob_target(MobTargets& candidates, core::EntityId entity,
                                                  EntityProfile& mob, MobBrain& brain,
                                                  sim::Body* body, double mob_dt) {
  const auto& value = *brain.behavior;
  if ((mob.mob == Mob::centipede_desert || mob.mob == Mob::centipede_desert_body) &&
      brain.underground) {
    brain.target = {};
    return nullptr;
  }
  auto& targets = candidates.targets;
  auto& interactions = candidates.interactions;
  const double aggro_memory = value.mechanic("aggroMemorySeconds", aggro_memory_seconds);
  // Aggression gate: Common/Unusual bees are passive even though the record's
  // base state is neutral.
  const bool rarity_allows_aggro =
      !value.aggro_min_rarity ||
      client_rarity(mob.rarity) >= client_rarity(*value.aggro_min_rarity);
  const bool friendly = InteractionRules::uses_summon_ai(mob, value);
  const bool always_passive = value.mechanic("neverLeavesPassive", 0) != 0;
  if (always_passive) {
    brain.target = {};
    brain.aggro = brain.provoked = false;
  }
  const bool can_aggro = rarity_allows_aggro && value.aggro != MobAggro::npc &&
                         value.aggro != MobAggro::object && !friendly && !always_passive;
  if (const auto* previous_target = brain.target.valid() ? profile(brain.target) : nullptr;
      previous_target && previous_target->petal == Petal::honey && !previous_target->orbit &&
      previous_target->health > 0 &&
      brain.honey_exposure_seconds < local_honey_immunity_exposure_seconds) {
    brain.honey_exposure_seconds += mob_dt;
    if (brain.honey_exposure_seconds >= local_honey_immunity_exposure_seconds) {
      record(event::MobHoneyImmune{brain.honey_exposure_seconds},
             entity, mob.owner_life, body->position);
    }
  }
  const bool stationary_obstacle =
      (value.idle == MobIdle::stationary && value.pursuit == MobPursuit::none) ||
      value.mechanic("immovable", 0) != 0;
  const bool accepts_honey = !friendly && !always_passive &&
                             brain.honey_exposure_seconds < local_honey_immunity_exposure_seconds &&
                             !stationary_obstacle && value.aggro != MobAggro::npc &&
                             value.aggro != MobAggro::object && mob.mob != Mob::hornet &&
                             mob.mob != Mob::bumble_bee && mob.mob != Mob::jellyfish &&
                             mob.mob != Mob::sandstorm && mob.mob != Mob::bubble &&
                             mob.mob != Mob::square;
  const auto honey_target = [&](core::EntityId candidate_id, const EntityProfile& candidate) {
    if (!accepts_honey || candidate.kind != EntityKind::petal || candidate.petal != Petal::honey ||
        candidate.orbit || candidate.health <= 0) {
      return false;
    }
    const auto* rules = definition_for_rarity(Petal::honey, candidate.rarity);
    const auto* honey_body = store_.find(candidate_id);
    if (!rules || !honey_body || !honey_body->alive) {
      return false;
    }
    const auto limit = rules->attributes.find("max_mob_rarity_index");
    if (limit == rules->attributes.end() || client_rarity(mob.rarity) > limit->second) {
      return false;
    }
    return (honey_body->position - body->position).length() <=
           std::max(candidate.effect_radius, candidate.radius) + mob.radius;
  };
  const auto visible_target = [&](const sim::Body& other, const EntityProfile& candidate) {
    return candidates.visible(*body, mob, friendly, other, candidate);
  };

  // Retain or acquire a target.
  const sim::Body* target = brain.target.valid() ? store_.find(brain.target) : nullptr;
  if (target && !target->alive) {
    target = nullptr;
  }
  if (target) {
    const auto* target_profile = profile(brain.target);
    // LOCAL: digger/gambler strict team targeting
    // LOCAL: owned corrupted digger team & unique corruption summon priority
    const bool digger_allowed =
        !mob.corrupted_digger || mob.digger_owner.valid() || !target_profile ||
        target_profile->kind == EntityKind::player ||
        is_friendly_body(*target_profile);
    const bool gambler_allowed =
        mob.mob != Mob::gambler || !target_profile ||
        target_profile->kind != EntityKind::mob ||
        valid_gambler_mob_target(target_profile->mob);
    const bool valid =
        target_profile && target_profile->health > 0 && gambler_allowed && digger_allowed &&
        visible_target(*target, *target_profile) &&
        (friendly ? interactions.summon_target(mob, *target_profile)
                  : interactions.wild_target(mob.mob, *target_profile) ||
                        honey_target(brain.target, *target_profile));
    if (!valid) {
      target = nullptr;
      brain.target = {};
      brain.aggro = false;
      brain.provoked = false;
      brain.fled = false;
      brain.sampled_target = {};
      brain.dash_until = 0;
      // LOCAL: keep shooter spin running after deaggro
      if (brain.shooter_special != ShooterSpecial::spin) {
        brain.special_until = 0;
        brain.shooter_special = ShooterSpecial::none;
        brain.summon_remaining = 0;
        brain.summon_next_at = 0;
        brain.summon_interval = 0;
        if (brain.special_projectile.valid()) erase_entity(brain.special_projectile);
        brain.special_projectile = {};
      }
      brain.lay_pause_until = 0;
      brain.egg_pending = false;
      brain.attached = {};
      // A Worm already braking for emergence keeps its committed trajectory.
      if (mob.mob != Mob::worm || brain.surface_at <= 0) brain.movement_velocity = {};
    }
  }
  if (!target && brain.target.valid()) {
    brain.target = {};
    brain.attached = {};
    brain.aggro = false;
    brain.provoked = false;
    brain.fled = false;
    brain.egg_pending = false;
    brain.lay_pause_until = 0;
    if (brain.shooter_special != ShooterSpecial::spin) {
      brain.special_until = 0;
      brain.shooter_special = ShooterSpecial::none;
      brain.summon_remaining = 0;
      brain.summon_next_at = 0;
      brain.summon_interval = 0;
      if (brain.special_projectile.valid()) erase_entity(brain.special_projectile);
      brain.special_projectile = {};
    }
  }
  if (target && value.mechanic("retainTargetUntilDeath", 0) == 0 && !brain.attached.valid()) {
    const auto* candidate = profile(brain.target);
    if (candidate && candidate->kind == EntityKind::petal &&
        candidate->petal == Petal::honey && !candidate->orbit) {
      // honey_target() already enforces Honey's attraction radius; do not let
      // a mob's shorter aggroRadius or zero aggroMemory drop the lure.
      brain.memory_until = elapsed_ + aggro_memory;
    } else {
      const double target_radius =
          (candidate ? candidate->radius : 0) * value.mechanic("aggroIncludesTargetRadius", 0);
      const double distance = (target->position - body->position).length();
      // Jungle shooters have a wider range for retaining an existing lock
      // than for acquiring it. Their recorded exits follow distance, rather
      // than the generic six-second out-of-sight grace.
      // Poo changes acquisition only; equipping it cannot shorten this range.
      const double retention =
          (aggro_radius(mob, value) + target_radius) * value.mechanic("aggroRetentionScale", 1);
      const bool bulb_retained =
          mob.mob == Mob::moth && candidate && candidate->kind == EntityKind::player &&
          player_attracts_with_bulb(candidate->owner_life, body->position, mob.radius);
      const bool moth_flee_retained =
          mob.mob == Mob::moth && brain.fled && candidate && candidate->kind == EntityKind::player;
      if (distance < retention || bulb_retained || moth_flee_retained) {
        brain.memory_until = elapsed_ + aggro_memory;
      } else if (aggro_memory <= 0 || elapsed_ >= brain.memory_until) {
        record(event::MobDisengage{distance - target_radius}, entity, mob.owner_life, body->position);
        target = nullptr;
        brain.target = {};
        brain.aggro = false;
        brain.provoked = false;
        brain.fled = false;
      }
    }
  }
  // A placed Honey has its own health and becomes the preferred target;
  // passive and neutral mobs do not need their ordinary aggression gate.
  if (accepts_honey && !brain.attached.valid() && !candidates.honey_targets.empty() &&
      (target ? profile(brain.target)->petal != Petal::honey
              : pyramid_illuminated(body->position, mob.radius))) {
    double best = std::numeric_limits<double>::infinity();
    for (const auto honey : candidates.honey_targets) {
      const auto* candidate = profile(honey);
      if (!candidate || !honey_target(honey, *candidate)) {
        continue;
      }
      const auto* honey_body = store_.find(honey);
      const double distance = (honey_body->position - body->position).length();
      if (distance < best && visible_target(*honey_body, *candidate)) {
        best = distance;
        brain.target = honey;
        target = honey_body;
        brain.aggro = true;
        brain.memory_until = elapsed_ + aggro_memory;
      }
    }
  }
  // LOCAL: periodic mob aggro switching (v3) — applies to all wild non-Honey
  // targets (including retainTargetUntilDeath mobs like ants/fire ants).
  // Switches every 8-15s (retrying immediately every tick if alone).
  // Worms always switch to a closer valid target when surfaced / right after popping up.
  // LOCAL: only naturally aggressive mobs aggro switch
  const bool naturally_aggressive =
      mob.corrupted_digger || value.aggro == MobAggro::aggressive ||
      (value.mechanics.contains("sightAggroMinRarity") &&
       client_rarity(mob.rarity) >= value.mechanic("sightAggroMinRarity"));
  if (target && can_aggro && naturally_aggressive && !brain.attached.valid() &&
      pyramid_illuminated(body->position, mob.radius)) {
    const auto* current_profile = profile(brain.target);
    const bool is_honey_lure =
        current_profile && current_profile->kind == EntityKind::petal &&
        current_profile->petal == Petal::honey && !current_profile->orbit;
    if (!is_honey_lure) {
      bool should_try_switch = false;
      bool worm_closer_only = false;
      // LOCAL: underground Worm retargets when another flower overlaps it
      bool worm_player_overlap = false;
      if (mob.mob == Mob::worm && brain.underground && brain.surface_at <= 0) {
        for (const auto& player : candidates.player_targets) {
          if (player.body->id == brain.target || !player.body->alive ||
              player.profile->health <= 0) {
            continue;
          }
          const double overlap_radius = mob.radius + player.profile->radius;
          if ((player.body->position - body->position).squared_length() <=
                  overlap_radius * overlap_radius &&
              candidates.visible(*body, mob, false, *player.body, *player.profile)) {
            worm_player_overlap = true;
            break;
          }
        }
      }
      {
        std::lock_guard<std::mutex> lock(aggro_switch_mutex());
        auto& state = aggro_switch_tables()[this][entity.slot];
        const bool prev_underground = state.was_underground;
        const bool worm_retarget =
            mob.mob == Mob::worm &&
            (!brain.underground || !prev_underground || worm_player_overlap);
        if (state.generation != entity.generation || state.target != brain.target ||
            elapsed_ + 1e-6 < state.started_at) {
          const double duration =
              local_aggro_switch_min_seconds +
              rng_.unit(core::RngStream::ecology) *
                  (local_aggro_switch_max_seconds - local_aggro_switch_min_seconds);
          state = {entity.generation, brain.target, elapsed_, elapsed_ + duration,
                   brain.underground};
        } else {
          state.was_underground = brain.underground;
          if (elapsed_ >= state.switch_at) {
            should_try_switch = true;
          }
        }
        if (worm_retarget) {
          should_try_switch = true;
          worm_closer_only = elapsed_ < state.switch_at;
        }
      }
      if (should_try_switch) {
        const double radius = aggro_radius(mob, value);
        const double target_radius_factor = value.mechanic("aggroIncludesTargetRadius", 0);
        const double current_dist =
            (target->position - body->position).length() -
            (current_profile ? current_profile->radius * target_radius_factor : 0.0);
        const sim::Body* alt_body = nullptr;
        double best = current_dist;
        for (const auto& player : candidates.player_targets) {
          if (player.body->id == brain.target || !player.body->alive ||
              player.profile->health <= 0) {
            continue;
          }
          const auto offset = player.body->position - body->position;
          const auto extra = player.profile->radius * target_radius_factor;
          const double player_reach =
              worm_player_overlap
                  ? std::max(radius * player.visibility, mob.radius + player.profile->radius)
                  : radius * player.visibility;
          const auto limit = std::min(player_reach, best) + extra;
          if (std::abs(offset.x) > limit || std::abs(offset.y) > limit) continue;
          const double distance = offset.length() - extra;
          if (distance <= player_reach && distance < best &&
              candidates.visible(*body, mob, false, *player.body, *player.profile)) {
            best = distance;
            alt_body = player.body;
          }
        }
        for (const auto id : candidates.summoned_targets) {
          if (id == brain.target || id == entity) continue;
          const auto* other = store_.find(id);
          const auto* candidate = profile(id);
          if (!other || !candidate || !other->alive || candidate->health <= 0) continue;
          const auto offset = other->position - body->position;
          const auto extra = candidate->radius * target_radius_factor;
          const auto limit = std::min(radius, best) + extra;
          if (std::abs(offset.x) > limit || std::abs(offset.y) > limit) continue;
          const double distance = offset.length() - extra;
          if (distance < radius && distance < best && visible_target(*other, *candidate)) {
            best = distance;
            alt_body = other;
          }
        }
        // LOCAL: Gambler switches onto combat mobs
        if (mob.mob == Mob::gambler) {
          const double extra = target_radius_factor > 1
                                   ? (target_radius_factor - 1) * targets.maximum_radius()
                                   : 0.0;
          const auto area = core::aabb_around(body->position, radius + extra);
          targets.index().query_if(area, candidates.nearby_targets, [&](std::size_t slot) {
            const auto* entry = profiles_.find_slot(slot);
            return entry && interactions.combat_mob(entry->second) &&
                   (mob.mob != Mob::gambler || valid_gambler_mob_target(entry->second.mob));
          });
          for (const auto slot : candidates.nearby_targets) {
            const auto* other = store_.find_slot(slot);
            if (!other || other->id == brain.target || other->id == entity || !other->alive) {
              continue;
            }
            const auto* candidate = profile(other->id);
            if (!candidate || candidate->health <= 0) continue;
            const auto offset = other->position - body->position;
            const auto pad = candidate->radius * target_radius_factor;
            const auto limit = std::min(radius, best) + pad;
            if (std::abs(offset.x) > limit || std::abs(offset.y) > limit) continue;
            const double distance = offset.length() - pad;
            if (distance < radius && distance < best && visible_target(*other, *candidate)) {
              best = distance;
              alt_body = other;
            }
          }
        }
        std::lock_guard<std::mutex> lock(aggro_switch_mutex());
        auto& state = aggro_switch_tables()[this][entity.slot];
        if (alt_body) {
          brain.target = alt_body->id;
          target = alt_body;
          brain.aggro = true;
          brain.memory_until = elapsed_ + aggro_memory;
          brain.sampled_target = {};
          const double duration =
              local_aggro_switch_min_seconds +
              rng_.unit(core::RngStream::ecology) *
                  (local_aggro_switch_max_seconds - local_aggro_switch_min_seconds);
          state = {entity.generation, brain.target, elapsed_, elapsed_ + duration,
                   brain.underground};
        } else if (!worm_closer_only) {
          state.switch_at = elapsed_ + local_aggro_switch_retry_seconds;
        }
      }
    }
  }
  if (!target && can_aggro && pyramid_illuminated(body->position, mob.radius) &&
      (!candidates.player_targets.empty() || !candidates.summoned_targets.empty() ||
       (mob.mob == Mob::mecha_flower && !candidates.non_mecha_generations.empty()) ||
       mob.mob == Mob::gambler || mob.corrupted_digger) &&
      seeks_target(mob, value, brain)) {
    const double radius = aggro_radius(mob, value);
    const double target_radius_factor = value.mechanic("aggroIncludesTargetRadius", 0);
    const auto* sample = candidates.sample(*body);
    const auto match = sample && sample->searched
                           ? sample->match
                           : candidates.nearest_player(*body, mob, radius, target_radius_factor);
    double best = match.distance;
    if (match.player) {
      brain.target = match.player->body->id;
      brain.aggro = true;
      brain.memory_until = elapsed_ + aggro_memory;
    }
    const auto consider = [&](const sim::Body& candidate, const EntityProfile& target_profile) {
      if (candidate.id == entity || !candidate.alive || target_profile.health <= 0) {
        return;
      }
      const auto offset = candidate.position - body->position;
      const auto padding = target_profile.radius * target_radius_factor;
      const auto limit = std::min(radius, best) + padding;
      if (std::abs(offset.x) > limit || std::abs(offset.y) > limit) return;
      const double distance = offset.length() - padding;
      if (distance < radius && distance < best &&
          visible_target(candidate, target_profile)) {
        best = distance;
        brain.target = candidate.id;
        brain.aggro = true;
        brain.memory_until = elapsed_ + aggro_memory;
      }
    };
    const auto consider_mobs = [&](const std::vector<std::uint32_t>& generations) {
      const double extra = target_radius_factor > 1
                               ? (target_radius_factor - 1) * targets.maximum_radius() : 0;
      const auto area = core::aabb_around(body->position, radius + extra);
      targets.index().query_if(area, candidates.nearby_targets, [&](std::size_t slot) {
        if (generations.empty()) {
          const auto* entry = profiles_.find_slot(slot);
          return entry && interactions.combat_mob(entry->second) &&
                 (mob.mob != Mob::gambler || valid_gambler_mob_target(entry->second.mob));
        }
        return slot < generations.size() && generations[slot] != 0;
      });
      for (const auto slot : candidates.nearby_targets) {
        const auto* other = store_.find_slot(slot);
        if (!other || (!generations.empty() && other->id.generation != generations[slot])) continue;
        if (const auto* candidate = profile(other->id)) consider(*other, *candidate);
      }
    };
    if (mob.mob == Mob::gambler) {
      consider_mobs({});
    } else if (!candidates.summon_generations.empty()) {
      consider_mobs(candidates.summon_generations);
    } else {
      for (const auto id : candidates.summoned_targets) {
        const auto* other = store_.find(id);
        if (const auto* candidate = profile(id); other && candidate) consider(*other, *candidate);
      }
    }
    if (mob.mob == Mob::mecha_flower && !candidates.non_mecha_generations.empty()) {
      consider_mobs(candidates.non_mecha_generations);
    }
  } else if (!target && friendly && !always_passive) {
    const double radius = aggro_radius(mob, value);
    const auto team_owner =
        mob.corrupted_digger && mob.digger_owner.valid() ? mob.digger_owner : mob.owner;
    const auto team_life =
        mob.corrupted_digger && mob.digger_owner.valid() ? mob.digger_owner_life : mob.owner_life;
    const auto* owner = team_life.valid() ? players_.find_life(team_life) : nullptr;
    const auto* owner_body =
        owner && owner->phase == sim::PlayerPhase::alive ? store_.find(owner->body) : nullptr;
    const auto anchor = owner_body && owner_body->alive ? owner_body->position : body->position;
    const bool owner_pvp_corrupted =
        team_owner.valid() && interactions.pvp_corrupted_account(team_owner);
    double best = std::numeric_limits<double>::max();
    int best_priority = std::numeric_limits<int>::max();
    const bool prioritizes_mobs =
        team_owner.valid() &&
        (mob.mob == Mob::ant_soldier || mob.mob == Mob::termite_soldier || mob.mob == Mob::beetle);
    const auto consider_summon_candidates = [&](core::Vec2 query_center) {
      targets.index().query_if(core::aabb_around(query_center, radius), candidates.nearby_targets,
                               [&](std::size_t slot) {
        const auto* entry = profiles_.find_slot(slot);
        return entry && (entry->second.kind == EntityKind::player ||
                         entry->second.kind == EntityKind::mob);
      });
      for (const auto slot : candidates.nearby_targets) {
        const auto* other = store_.find_slot(slot);
        if (!other || !other->alive) {
          continue;
        }
        const auto* candidate_profile = profile(other->id);
        if (!candidate_profile || candidate_profile->health <= 0 ||
            !interactions.summon_target(mob, *candidate_profile)) {
          continue;
        }
        const double query_distance = (other->position - query_center).length();
        if (query_distance >= radius) {
          continue;
        }
        const double owner_distance = (other->position - anchor).length();
        const auto aggression = prioritizes_mobs && candidate_profile->mob != Mob::none
                                    ? behavior(candidate_profile->mob).aggro
                                    : MobAggro::passive;
        const bool enemy_flower_side =
            owner_pvp_corrupted &&
            (candidate_profile->kind == EntityKind::player ||
             candidate_profile->owner.valid() ||
             (candidate_profile->corrupted_digger && candidate_profile->digger_owner.valid()));
        const int priority = !prioritizes_mobs || enemy_flower_side ? 0
                             : aggression == MobAggro::aggressive   ? 0
                             : aggression == MobAggro::neutral      ? 1
                                                                    : 2;
        if ((priority < best_priority || (priority == best_priority && owner_distance < best)) &&
            visible_target(*other, *candidate_profile)) {
          best = owner_distance;
          best_priority = priority;
          brain.target = other->id;
          brain.aggro = true;
          brain.memory_until = elapsed_ + aggro_memory;
        }
      }
    };
    consider_summon_candidates(anchor);
    if ((anchor - body->position).squared_length() > 1.0) {
      consider_summon_candidates(body->position);
    }
  }
  if (brain.target.valid()) {
    target = store_.find(brain.target);
    if (!target) {
      brain.target = {};
    }
  }
  if (brain.aggro && elapsed_ > brain.memory_until &&
      value.mechanic("retainTargetUntilDeath", 0) == 0 && !brain.attached.valid()) {
    brain.aggro = false;
    brain.provoked = false;
    brain.fled = false;
  }

  return target;
}

}  // namespace florr::world
