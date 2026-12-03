// =============================================================================
// game.cpp — SDL3 callback-style entry point.
//
// SDL_MAIN_USE_CALLBACKS must be defined BEFORE <SDL3/SDL_main.h> is seen so
// SDL supplies its own main() (WinMain on Windows, the emscripten_set_main_loop
// wiring on web) and drives SDL_AppInit/Event/Iterate/Quit for us. That means:
//   - no manual SDL_PollEvent loop
//   - on Emscripten, SDL_AppIterate is invoked once per requestAnimationFrame
//     automatically (no emscripten_set_main_loop / emscripten_cancel_main_loop)
//   - identical source compiles for desktop and web
// =============================================================================
#define SDL_MAIN_USE_CALLBACKS 1

#include "game.h"
#include <SDL3/SDL_main.h>

// Registers GameScript with the engine's ScriptRegistry under the key
// "game", matching the stem of whatever script_attached path scene JSON
// files use (e.g. "OpenWorld/scripts/GameScript.cpp"). This is what lets
// SceneParser::loadFromFile()/ProjectScript_loadFromFile() and
// change_scene() instantiate a GameScript polymorphically through nothing
// but a ScriptBase* — no code in engine.h needs to know GameScript exists.
REGISTER_SCRIPT(GameScript, "game");

// Reverse lookup: Box2D body index → ECS entity. Rebuilt in onStart() right
// after physics_sync_system() has created every body, so checkCollisions()
// can resolve "which entity owns this contact" in O(1) instead of scanning
// the whole world per contact.
namespace {
    std::unordered_map<uint32_t, Entity> g_bodyToEntity;
}

static int reason = 0;

// Ensures the theme song isn't replayed when the restart button is clicked.
static bool startedPlayingSongForSession = false;

SDL_FRect GamepadCursorIconSrcRect  = {0.0f, 0.0f, 32.0f, 32.0f};
SDL_FRect GamepadCursorIconDestRect = {0.0f, 0.0f, 32.0f, 32.0f};
SDL_FRect* GCISRPtr = &GamepadCursorIconSrcRect;
SDL_FRect* GCIDRPtr = &GamepadCursorIconDestRect;

// ---------------------------------------------------------------------------
// Shared per-frame helpers
//
// Both desktop and Emscripten must step physics, sync the ECS from Box2D,
// and render identically. Keeping a single implementation here means that
// class of bug can't happen again.
// ---------------------------------------------------------------------------

static GameScript* ActiveGameScript(GameContext& ctx) {
    if (!ctx.scene || !ctx.scene->script) return nullptr;
    return dynamic_cast<GameScript*>(ctx.scene->script.get());
}

static void StepPhysicsAndSync(GameContext& ctx, float dt) {
    if (!ctx.physicsWorld) return;

    constexpr float kMinStep = 1.0f / 1000.0f;
    constexpr float kMaxStep = 1.0f / 30.0f;
    const float stepDt = std::clamp(dt, kMinStep, kMaxStep);

    ctx.physicsWorld->Step(stepDt, 4);
    movement_system(ctx.scene->world, dt);

    GameScript* script = ActiveGameScript(ctx);
    if (!script) return;

    // Keep the player inside world bounds.
    if (script->player != (Entity)-1 &&
        ctx.scene->world.has_physics_body[script->player] &&
        b2Body_IsValid(ctx.scene->world.physics_body_pool[script->player].bodyId) &&
        ctx.camera.boundsEnabled)
    {
        auto& pos = ctx.scene->world.position_pool[script->player];

        float w = ctx.scene->world.has_rectangle_shape[script->player]
                ? ctx.scene->world.rectangle_shape_pool[script->player].w : 50.0f;
        float h = ctx.scene->world.has_rectangle_shape[script->player]
                ? ctx.scene->world.rectangle_shape_pool[script->player].h : 50.0f;

        float minX = ctx.camera.boundsMinX;
        float maxX = ctx.camera.boundsMaxX - w;
        float minY = ctx.camera.boundsMinY;
        float maxY = ctx.camera.boundsMaxY - h;

        if (minX > maxX) maxX = minX;
        if (minY > maxY) maxY = minY;

        float clampedX = std::clamp(pos.x, minX, maxX);
        float clampedY = std::clamp(pos.y, minY, maxY);

        if (clampedX != pos.x || clampedY != pos.y) {
            pos.x = clampedX;
            pos.y = clampedY;

            b2BodyId bid = ctx.scene->world.physics_body_pool[script->player].bodyId;
            b2Body_SetTransform(bid,
                Physics::PxToM(b2Vec2{ pos.x + w * 0.5f, pos.y + h * 0.5f }),
                b2Body_GetRotation(bid));
            b2Body_SetLinearVelocity(bid, b2Vec2_zero);
        }
    }

    // Re-center camera AFTER the physics step, so it tracks the just-synced
    // player position instead of lagging one frame behind.
    if (script->player != (Entity)-1 &&
        ctx.scene->world.has_position[script->player] &&
        ctx.scene->world.has_rectangle_shape[script->player])
    {
        ctx.camera.centerOnEntity(ctx.scene->world.position_pool[script->player],
            ctx.scene->world.rectangle_shape_pool[script->player].w,
            ctx.scene->world.rectangle_shape_pool[script->player].h);

        int winW, winH;
        SDL_GetWindowSize(ctx.window, &winW, &winH);
        ctx.camera.setupForCanvas(0.0f, 0.0f, (float)winW, (float)winH);
        ctx.camera.clampToBounds(winW, winH);
    }
}

static void RenderFrame(SDL_Renderer* renderer, SDL_Window* window, GameContext& ctx) {
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    // Prime the per-frame AutoScale cache. Every per-entity render call
    // below (render_entity_texture, render_entity_animation, Healthbar,
    // WaterBar, FoodBar) reads the cached value instead of re-querying the
    // window size — which on Emscripten means a JS interop call per entity
    // per frame.
    Engine::RefreshFrameAutoScale(renderer);

    SDL_SetRenderDrawColor(renderer, 10, 10, 20, 255);
    SDL_RenderClear(renderer);

    int winW, winH;
    SDL_GetWindowSize(ctx.window, &winW, &winH);

    SDL_FRect visibleWorld = Tools::computeVisibleWorldRect(ctx.camera, winW, winH);

    GameScript* script = ActiveGameScript(ctx);

    if (script) {
        script->bgMap.render(renderer, ctx.camera, visibleWorld);
    }

    std::vector<Entity> exclude;
    bool ySortEnabled = true;
    Tools::YSortAnchor ySortAnchor = Tools::YSortAnchor::Bottom;
    if (script) {
        exclude = { script->background, script->puddle };
        ySortEnabled = script->ySortEnabled;
        ySortAnchor = script->ySortAnchor;
    }

    std::vector<Entity> renderOrder = Tools::buildVisibleRenderOrder(
        ctx.scene->world, visibleWorld, exclude,
        ySortEnabled, ySortAnchor);

    for (Entity i : renderOrder) {
        if (script && script->vanishEffects.isActive(i)) continue;

        SDL_FPoint screenPos = ctx.camera.worldToScreen(
            ctx.scene->world.position_pool[i].x,
            ctx.scene->world.position_pool[i].y);

        if (ctx.scene->world.has_animation_state[i])
            render_entity_animation(renderer, ctx.scene->world, i, screenPos.x, screenPos.y, ctx.camera.zoom);
        else if (ctx.scene->world.has_texture_ref[i])
            render_entity_texture(renderer, ctx.scene->world, i, screenPos.x, screenPos.y, ctx.camera.zoom);

        if (ctx.scene->world.has_tilemap[i]) {
            render_entity_tilemap(renderer, ctx.scene->world, i, screenPos.x, screenPos.y, ctx.camera.zoom);
        }
    }

    if (ctx.scene->script) {
        ctx.scene->script->onDraw();
    }

    for (auto& elem : ctx.scene->guiElements) {
        elem->render(0.0f, 0.0f);
    }

    if (script && script->drawPhysicsDebug) {
        draw_physics_debug_overlay(renderer, ctx.scene->world, ctx.camera);
    }

    if (script) {
        script->minimap.render(renderer, ctx.scene->world, script->player,
                               script->importantEntities, winW, winH);

        if (script->player != (Entity)-1 && ctx.scene->world.has_position[script->player]) {
            SDL_FPoint playerScreen = ctx.camera.worldToScreen(
                ctx.scene->world.position_pool[script->player].x,
                ctx.scene->world.position_pool[script->player].y);

            float healthbarUiScale = Engine::FrameAutoScale(renderer);
            script->healthbar.render(renderer,
                playerScreen.x,
                playerScreen.y + healthbarOffsetY * healthbarUiScale);
        }
    }

    if (ctx.gamepad && !ActiveGameScript(ctx)) {
        GCIDRPtr->x = ctx.gamepadCursorX;
        GCIDRPtr->y = ctx.gamepadCursorY;
        SDL_RenderTexture(renderer, ProjectScript_IMG_GetTexture("GamePadCursorIcon"),
                          GCISRPtr, GCIDRPtr);
    }

    SDL_RenderPresent(renderer);
}

// =============================================================================
// GameScript implementation
// =============================================================================

void GameScript::buildBiomeGrid() {
    biomes.clear();

    auto addBiome = [&](const std::string& tex, int gx, int gy, int id) {
        biomes.push_back({tex, gx, gy, id});
    };

    addBiome("snowBackground",   0, 0, 2);
    addBiome("snowBackground",   1, 0, 2);
    addBiome("snowBackground",   2, 0, 2);

    addBiome("grassBackground",  0, 1, 0);
    addBiome("snowBackground",   1, 1, 2);
    addBiome("grassBackground",  2, 1, 0);

    addBiome("grassBackground",  0, 2, 0);
    addBiome("grassBackground",  1, 2, 0);
    addBiome("grassBackground",  2, 2, 0);

    addBiome("grassBackground",  0, 3, 0);
    addBiome("desertBackground", 1, 3, 1);
    addBiome("grassBackground",  2, 3, 0);

    addBiome("desertBackground", 0, 4, 1);
    addBiome("desertBackground", 1, 4, 1);
    addBiome("desertBackground", 2, 4, 1);
}

void GameScript::rebuildBgMap() {
    if (!(ctx && ctx->scene) || background == (Entity)-1) return;
    if (!ctx->scene->world.has_rectangle_shape[background] ||
        !ctx->scene->world.has_position[background]) return;

    bgMap.tileWidth  = ctx->scene->world.rectangle_shape_pool[background].w;
    bgMap.tileHeight = ctx->scene->world.rectangle_shape_pool[background].h;

    float originX = ctx->scene->world.position_pool[background].x;
    float originY = ctx->scene->world.position_pool[background].y;

    bgMap.clear();

    for (const Biome& biome : biomes) {
        float biomeOriginX = originX + biome.gridX * biomeTileCountX * bgMap.tileWidth;
        float biomeOriginY = originY + biome.gridY * biomeTileCountY * bgMap.tileHeight;
        bgMap.addRegion(biomeOriginX, biomeOriginY,
                        biomeTileCountX * bgMap.tileWidth,
                        biomeTileCountY * bgMap.tileHeight,
                        biome.textureName);
    }

    float totalW = biomeGridW * biomeTileCountX * bgMap.tileWidth;
    float totalH = biomeGridH * biomeTileCountY * bgMap.tileHeight;

    ctx->camera.setBounds(originX, originX + totalW, originY, originY + totalH, true);
    minimap.setWorldBounds(originX, originX + totalW, originY, originY + totalH);

    std::vector<Tools::MinimapBiome> miniBiomes;
    for (const Biome& b : biomes) {
        Tools::MinimapBiome mb;
        mb.textureName = b.textureName;
        mb.gridX = b.gridX;
        mb.gridY = b.gridY;
        mb.id = b.id;

        if (b.textureName.find("grass") != std::string::npos)       { mb.colorG = 140; }
        else if (b.textureName.find("snow") != std::string::npos)  { mb.colorR = 200; mb.colorG = 200; mb.colorB = 220; }
        else if (b.textureName.find("desert") != std::string::npos){ mb.colorR = 200; mb.colorG = 170; mb.colorB = 80; }
        miniBiomes.push_back(mb);
    }
    minimap.setBiomeGrid(miniBiomes, bgMap.tileWidth, bgMap.tileHeight,
                         biomeTileCountX, biomeTileCountY);
}

const Biome* GameScript::getBiomeAt(float worldX, float worldY) const {
    if (!(ctx && ctx->scene) || background == (Entity)-1) return nullptr;
    if (!ctx->scene->world.has_position[background]) return nullptr;

    float originX = ctx->scene->world.position_pool[background].x;
    float originY = ctx->scene->world.position_pool[background].y;

    float cellW = biomeTileCountX * bgMap.tileWidth;
    float cellH = biomeTileCountY * bgMap.tileHeight;
    if (cellW <= 0.0f || cellH <= 0.0f) return nullptr;

    int gx = (int)std::floor((worldX - originX) / cellW);
    int gy = (int)std::floor((worldY - originY) / cellH);

    for (const Biome& b : biomes) {
        if (b.gridX == gx && b.gridY == gy) return &b;
    }
    return nullptr;
}

void GameScript::spawnRandomDecorations() {
    if (!(ctx && ctx->scene)) return;

    static std::mt19937 rng(std::random_device{}());
    decorationEntities.clear();

    auto scatterForBiomeExtraSources = [&](const Biome& biome,
                                            const std::vector<Entity>& sources,
                                            const std::vector<int>& counts) {
        float biomeOriginX = ctx->camera.boundsMinX + biome.gridX * biomeTileCountX * bgMap.tileWidth;
        float biomeOriginY = ctx->camera.boundsMinY + biome.gridY * biomeTileCountY * bgMap.tileHeight;
        float biomeW = biomeTileCountX * bgMap.tileWidth;
        float biomeH = biomeTileCountY * bgMap.tileHeight;

        for (size_t i = 0; i < sources.size(); i++) {
            Tools::scatterDecorations(ctx->scene->world, sources[i], counts[i],
                                      biomeOriginX, biomeOriginX + biomeW,
                                      biomeOriginY, biomeOriginY + biomeH,
                                      rng, decorationEntities);
        }
    };

    for (const Biome& biome : biomes) {
        switch (biome.id) {
            case 0: {
                std::vector<Entity> sources = {flower, grass, fruitTree, puddle};
                std::vector<int> counts = {10,10,10,10};
                scatterForBiomeExtraSources(biome, sources, counts);
                break;
            }
            case 1: {
                std::vector<Entity> sources = {catcus, fruitTree, emptyTree, puddle};
                std::vector<int> counts = {10,10,10,10};
                scatterForBiomeExtraSources(biome, sources, counts);
                break;
            }
            case 2: {
                std::vector<Entity> sources = {iceCrystal, snowyEmptyTree, fruitTree, puddle};
                std::vector<int> counts = {10,10,10,10};
                scatterForBiomeExtraSources(biome, sources, counts);
                break;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// User progress
// ---------------------------------------------------------------------------
struct UserProgress {
    int checkpoints_completed = 0;
};

UserProgress userProgress;

void loadUserProgress(std::string filepath) {
    std::ifstream file((getProjectsRootForScripts() / std::filesystem::path(filepath)).string());
    nlohmann::json j;
    file >> j;
    userProgress.checkpoints_completed = j.value("checkpoints_completed", 0);
}

void saveUserProgress(UserProgress& userProgress, const std::string& filepath) {
    nlohmann::json j;
    j["checkpoints_completed"] = userProgress.checkpoints_completed;
    std::ofstream outFile((getProjectsRootForScripts() / std::filesystem::path(filepath)).string());
    outFile << j.dump(4);
}

// ---------------------------------------------------------------------------
// onStart
// ---------------------------------------------------------------------------
void GameScript::onStart() {
    if (!(ctx && ctx->scene)) return;

    deathState = false;
    elapsed = 0.0f;
    ctx->camera.zoom = 1.2f;

    ySortEnabled = true;
    ySortAnchor  = Tools::YSortAnchor::Bottom;

    loadUserProgress("OpenWorld/userdata/userdata.json");

    player     = findEntityByName(ctx->scene, "Player");
    background = findEntityByName(ctx->scene, "Background");
    if (player == (Entity)-1 || background == (Entity)-1) return;

    ctx->scene->world.add_texture_ref(background);
    ctx->scene->world.texture_ref_pool[background].resourceName = "grassBackground";
    ctx->scene->world.add_z_index(background);
    ctx->scene->world.z_index_pool[background].z = 0;

    if (!ctx->scene->world.has_physics_body[player]) {
        ctx->scene->world.add_physics_body(player);
    }
    auto& playerPhys = ctx->scene->world.physics_body_pool[player];
    playerPhys.bodyType  = b2_dynamicBody;
    playerPhys.bodyId    = b2_nullBodyId;
    playerPhys.density   = 1.0f;
    playerPhys.isSensor  = false;
    playerPhys.category  = Physics::LAYER_1;
    playerPhys.mask      = Physics::LAYER_ALL;

    if (player != (Entity)-1) {
        ctx->scene->world.add_z_index(player);
        ctx->scene->world.z_index_pool[player].z = 1;
    }

    buildBiomeGrid();
    rebuildBgMap();

    flower         = findEntityByName(ctx->scene, "flower");
    grass          = findEntityByName(ctx->scene, "grass");
    catcus         = findEntityByName(ctx->scene, "catcus");
    emptyTree      = findEntityByName(ctx->scene, "emptyTree");
    iceCrystal     = findEntityByName(ctx->scene, "iceCrystal");
    snowyEmptyTree = findEntityByName(ctx->scene, "snowyEmptyTree");
    puddle         = findEntityByName(ctx->scene, "puddle");
    fruitTree      = findEntityByName(ctx->scene, "fruitTree");
    path0deg       = findEntityByName(ctx->scene, "path0deg");
    path90deg      = findEntityByName(ctx->scene, "path90deg");
    MathHorseMen   = findEntityByName(ctx->scene, "MathHorseMen");

    auto setZ = [&](Entity e, int z) {
        if (e != (Entity)-1) {
            if (!ctx->scene->world.has_z_index[e]) ctx->scene->world.add_z_index(e);
            ctx->scene->world.z_index_pool[e].z = z;
        }
    };

    setZ(flower, 1);
    setZ(grass, 1);
    setZ(MathHorseMen, 1);
    setZ(emptyTree, 1);
    setZ(iceCrystal, 1);
    setZ(snowyEmptyTree, 1);
    setZ(puddle, 0);
    setZ(path0deg, 0);
    setZ(path90deg, 0);
    setZ(catcus, 1);
    setZ(fruitTree, 1);

    switch (userProgress.checkpoints_completed) {
        case 0:
            ctx->scene->world.position_pool[player].x = 7470;
            ctx->scene->world.position_pool[player].y = 7435.5;
            break;
    }

    // --- .world file path ---
    std::string worldFilePath = ctx->sceneFilePath;
    size_t dot = worldFilePath.rfind('.');
    if (dot != std::string::npos) {
        worldFilePath = worldFilePath.substr(0, dot) + ".world";
    } else {
        worldFilePath += ".world";
    }

    bool worldLoaded = WorldBinary::load(worldFilePath, ctx->scene->world, decorationEntities,
                                         ctx->scene->areBiomesAndEntitiesGenerated, ctx->scene->projectRoot);

    if (!worldLoaded || !shouldStopRegeneration) {
        spawnRandomDecorations();

        Tools::cleanupOutOfBoundsDecorations(ctx->scene->world, decorationEntities,
            ctx->camera.boundsMinX, ctx->camera.boundsMaxX,
            ctx->camera.boundsMinY, ctx->camera.boundsMaxY);

        if (shouldStopRegeneration) {
            ctx->scene->areBiomesAndEntitiesGenerated = true;
        }

#ifndef __EMSCRIPTEN__
        // Emscripten preloads the project folder read-only, so this write
        // either fails silently or forces an async syncfs stall on the
        // frame it fires. Bake the .world file into the repo instead and
        // let web load it read-only.
        WorldBinary::save(worldFilePath, ctx->scene->world, decorationEntities,
                          ctx->scene->areBiomesAndEntitiesGenerated, ctx->scene->projectRoot);
#endif
    }

    // ── Strip physics from purely-visual decorations ────────────────────
    // On desktop, having ~1500 static bodies was fine. On web it isn't:
    // Box2D runs single-threaded under WASM, and every b2Body_* / SDL_*
    // call crosses the JS↔WASM bridge. Only these decoration types
    // actually need to live in the physics world — puddles (sensors),
    // cacti (obstacles), fruit trees (sensors). Everything else is pure
    // visual noise.
    for (Entity e : decorationEntities) {
        if (e == (Entity)-1) continue;

        const std::string& name = ctx->scene->world.has_metadata[e]
            ? ctx->scene->world.metadata_pool[e].name
            : std::string();

        bool needsPhysics =
            Tools::contains(name, "puddle")     ||
            Tools::contains(name, "catcus")     ||
            Tools::contains(name, "fruitTree");

        if (!needsPhysics) {
            ctx->scene->world.has_physics_body[e] = 0;
            continue;
        }

        auto& phys = ctx->scene->world.physics_body_pool[e];
        phys.bodyType = b2_staticBody;
        phys.category = Physics::LAYER_2;
        phys.mask     = Physics::LAYER_1;
        phys.isSensor = Tools::contains(name, "puddle");
    }

    // Configure physics for the MathHorseMen encounter markers.
    for (Entity e = 0; e < ctx->scene->world.entity_count; e++) {
        if (ctx->scene->world.has_metadata[e] &&
            Tools::contains(ctx->scene->world.metadata_pool[e].name, "MathHorseMen"))
        {
            if (ctx->scene->world.has_physics_body[e]) {
                auto& phys = ctx->scene->world.physics_body_pool[e];
                phys.bodyType = b2_staticBody;
                phys.category = Physics::LAYER_2;
                phys.mask     = Physics::LAYER_1;
                phys.isSensor = true;
            }
        }
    }

    if (ctx->physicsWorld) {
        physics_sync_system(ctx->scene->world, *ctx->physicsWorld, player);

        b2Body_SetFixedRotation(ctx->scene->world.physics_body_pool[player].bodyId, true);
        b2Body_SetLinearDamping(ctx->scene->world.physics_body_pool[player].bodyId, 8.0f);

        // ── Body → Entity lookup table ─────────────────────────────────
        // checkCollisions() would otherwise scan the entire entity table
        // per contact to figure out which entity a Box2D body belonged to.
        g_bodyToEntity.clear();
        g_bodyToEntity.reserve(ctx->scene->world.entity_count);
        for (Entity i = 0; i < ctx->scene->world.entity_count; ++i) {
            if (!ctx->scene->world.has_physics_body[i]) continue;
            auto& phys = ctx->scene->world.physics_body_pool[i];
            if (b2Body_IsValid(phys.bodyId)) {
                g_bodyToEntity[phys.bodyId.index1] = i;
            }
        }
    }

    waterbar = WaterBar(WaterNFoodMaxValue, WaterNFoodBarWidth, WaterNFoodBarHeight);
    isDrinking = false;
    drinkTimer = 0.0f;

    foodbar = FoodBar(WaterNFoodMaxValue, WaterNFoodBarWidth, WaterNFoodBarHeight);
    isEating = false;
    eatTimer = 0.0f;

    movementLocked = false;
    isMathDialogActive = false;

    mathDialog = std::make_unique<MathDialog>(
        ctx->renderer,
        ctx->textEngine,
        ProjectScript_TTF_GetFont("mathFont"),
        ctx->window,
        ctx->gamepad,
        [this](bool correct) { onMathAnswer(correct); });

    int winW, winH;
    SDL_GetWindowSize(ctx->window, &winW, &winH);
    ctx->camera.setupForCanvas(0.0f, 0.0f, (float)winW, (float)winH);

    if (player != (Entity)-1) {
        float w = ctx->scene->world.has_rectangle_shape[player]
                ? ctx->scene->world.rectangle_shape_pool[player].w : 50.0f;
        float h = ctx->scene->world.has_rectangle_shape[player]
                ? ctx->scene->world.rectangle_shape_pool[player].h : 50.0f;
        ctx->camera.centerOnEntity(ctx->scene->world.position_pool[player], w, h);
        ctx->camera.clampToBounds(winW, winH);
    }

    ECSWorld* cutsceneWorld = &ctx->scene->world;
    playerCutsceneTracks.world = cutsceneWorld;
    if (player != (Entity)-1) {
        playerCutsceneTracks.target = player;
    }
    enemyCutsceneTracks.world = cutsceneWorld;

    healthbar.startHeartbeat = [&]() { ProjectScript_MIXER_PlayLoopingSound("heartbeat", 0.7f, 1.0f); };
    healthbar.stopHeartbeat  = [&]() { ProjectScript_MIXER_StopSound("heartbeat"); };

    g_resources.AudioManager.PlaySong("main", true, 0.8f, 0.65f, -1);
    startedPlayingSongForSession = true;
}

// ---------------------------------------------------------------------------
// Collisions
// ---------------------------------------------------------------------------
void GameScript::checkCollisions(float dt) {
    if (!ctx || !ctx->scene || player == (Entity)-1) return;
    if (!ctx->scene->world.has_physics_body[player]) return;

    auto& playerPhys = ctx->scene->world.physics_body_pool[player];
    if (!b2Body_IsValid(playerPhys.bodyId)) return;
    if (knockbackTimer > 0.0f) return;

    b2BodyId playerBodyId = playerPhys.bodyId;

    int capacity = b2Body_GetContactCapacity(playerBodyId);
    if (capacity <= 0) return;

    std::vector<b2ContactData> contactData(capacity);
    int count = b2Body_GetContactData(playerBodyId, contactData.data(), capacity);

    for (int i = 0; i < count; ++i) {
        b2ShapeId shapeA = contactData[i].shapeIdA;
        b2ShapeId shapeB = contactData[i].shapeIdB;

        b2BodyId bodyA = b2Shape_GetBody(shapeA);
        b2BodyId bodyB = b2Shape_GetBody(shapeB);

        bool isPlayerA = (bodyA.index1 == playerBodyId.index1 &&
                          bodyA.generation == playerBodyId.generation);
        b2BodyId otherBodyId = isPlayerA ? bodyB : bodyA;

        // O(1) body→entity lookup; the map was built in onStart() right
        // after physics_sync_system() created every body.
        auto it = g_bodyToEntity.find(otherBodyId.index1);
        if (it == g_bodyToEntity.end()) continue;

        Entity e = it->second;
        auto& hitPhys = ctx->scene->world.physics_body_pool[e];
        if (!b2Body_IsValid(hitPhys.bodyId) ||
            hitPhys.bodyId.generation != otherBodyId.generation ||
            !ctx->scene->world.has_metadata[e]) continue;

        const std::string& hitName = ctx->scene->world.metadata_pool[e].name;

        if (Tools::contains(hitName, "catcus")) {
            healthbar.damage(10.0f);
            ProjectScript_MIXER_PlaySound("punch", 0.7, 1.0);
            ProjectScript_MIXER_PlaySound("pain");

            b2Vec2 normal = contactData[i].manifold.normal;
            b2Vec2 bounceDir = isPlayerA ? b2Vec2{-normal.x, -normal.y} : normal;

            constexpr float ppm = Physics::PIXELS_PER_METER;
            b2Body_SetLinearVelocity(
                playerBodyId,
                b2Vec2{ bounceDir.x * knockbackSpeed / ppm,
                        bounceDir.y * knockbackSpeed / ppm });

            knockbackTimer = 0.25f;
            SDL_RumbleGamepad(ctx->gamepad, 0xC000, 0xFFFF, 200);

            if (healthbar.getCurrentVal() <= 0) {
                deathState = true;
                if (!vanishEffects.isActive(player)) {
                    vanishEffects.start(player);
                }
            }
            return;
        }
        else if (Tools::contains(hitName, "fruitTree")) {
            if (foodbar.getPercentage() <= 0.3f && !isMathDialogActive) {
                reason = 1;
                showMathDialog();
                movementLocked = true;
                return;
            }
        }
    }
}

void GameScript::checkContacts(float dt) {
    if (!ctx || !ctx->scene || player == (Entity)-1) return;
    if (!ctx->scene->world.has_physics_body[player]) return;

    Physics::PhysicsWorld* pw = ctx->physicsWorld;
    b2WorldId worldId = pw->GetHandle();

    b2SensorEvents sensorEvents = b2World_GetSensorEvents(worldId);

    for (int i = 0; i < sensorEvents.beginCount; ++i) {
        b2SensorBeginTouchEvent* event = sensorEvents.beginEvents + i;
        handleSensorTouch(event->sensorShapeId, event->visitorShapeId, true);
    }
    for (int i = 0; i < sensorEvents.endCount; ++i) {
        b2SensorEndTouchEvent* event = sensorEvents.endEvents + i;
        handleSensorTouch(event->sensorShapeId, event->visitorShapeId, false);
    }
}

void GameScript::handleSensorTouch(b2ShapeId sensorShape, b2ShapeId visitorShape, bool isBegin) {
    Entity sensorEntity  = (Entity)(intptr_t)b2Shape_GetUserData(sensorShape);
    Entity visitorEntity = (Entity)(intptr_t)b2Shape_GetUserData(visitorShape);

    if (sensorEntity == (Entity)-1) return;
    if (!ctx->scene->world.has_metadata[sensorEntity]) return;

    if (isBegin) {
        if (visitorEntity != player) return;

        if (Tools::contains(ctx->scene->world.metadata_pool[sensorEntity].name, "puddle")) {
            if (puddleContactCount == 0) {
                moveSpeed = slowSpeed;
                isInPuddle = true;
                ProjectScript_MIXER_PlaySound("water", 1.0, 1.0);
            }
            puddleContactCount++;
        } else if (Tools::contains(ctx->scene->world.metadata_pool[sensorEntity].name, "MathHorseMen")) {
            if (mathHorseMenContactCount == 0) {
                g_resources.AudioManager.StopSong("main");
                approacherEntity = visitorEntity;
                challengerEntity = sensorEntity;
                g_resources.AudioManager.PlaySfx("activated", 0.65f, 1.0f);
                isInCombat = true;
                Attack();
            }
            mathHorseMenContactCount++;
        }
    } else {
        if (Tools::contains(ctx->scene->world.metadata_pool[sensorEntity].name, "puddle")) {
            if (puddleContactCount > 0) {
                puddleContactCount--;
                if (puddleContactCount == 0) {
                    moveSpeed = normalSpeed;
                    isInPuddle = false;
                }
            }
        } else if (Tools::contains(ctx->scene->world.metadata_pool[sensorEntity].name, "MathHorseMen")) {
            if (mathHorseMenContactCount > 0) {
                mathHorseMenContactCount--;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Bars
// ---------------------------------------------------------------------------
WaterBar::WaterBar(float max, float width, float height)
    : maxValue(max), currentValue(max), barWidth(width), barHeight(height) {}

void WaterBar::damage(float amount) {
    currentValue = std::max(0.0f, currentValue - amount);
}

void WaterBar::heal(float amount) {
    currentValue = std::min(maxValue, currentValue + amount);
}

float WaterBar::getCurrentVal() const { return currentValue; }
float WaterBar::getPercentage() const { return currentValue / maxValue; }

void WaterBar::render(SDL_Renderer* renderer, float screenX, float screenY) {
    if (currentValue <= 0) return;

    float uiScale = Engine::FrameAutoScale(renderer);
    float scaledWidth  = barWidth  * uiScale;
    float scaledHeight = barHeight * uiScale;

    SDL_FRect bgRect = { screenX, screenY, scaledWidth, scaledHeight };
    SDL_SetRenderDrawColor(renderer, 40, 40, 40, 255);
    SDL_RenderRect(renderer, &bgRect);

    float fillWidth = getPercentage() * scaledWidth;
    SDL_FRect fillRect = { screenX, screenY, fillWidth, scaledHeight };
    SDL_SetRenderDrawColor(renderer, 50, 150, 255, 255);
    SDL_RenderFillRect(renderer, &fillRect);
}

void FoodBar::render(SDL_Renderer* renderer, float screenX, float screenY) {
    if (currentValue <= 0) return;

    float uiScale = Engine::FrameAutoScale(renderer);
    float scaledWidth  = barWidth  * uiScale;
    float scaledHeight = barHeight * uiScale;

    SDL_FRect bgRect = { screenX, screenY, scaledWidth, scaledHeight };
    SDL_SetRenderDrawColor(renderer, 40, 40, 40, 255);
    SDL_RenderRect(renderer, &bgRect);

    float fillWidth = getPercentage() * scaledWidth;
    SDL_FRect fillRect = { screenX, screenY, fillWidth, scaledHeight };
    SDL_SetRenderDrawColor(renderer, 255, 255, 0, 255);
    SDL_RenderFillRect(renderer, &fillRect);
}

// ---------------------------------------------------------------------------
// MathDialog
// ---------------------------------------------------------------------------
class MathDialog : public Gui::Dialog {
public:
    MathDialog(SDL_Renderer* renderer, TTF_TextEngine* textEngine, TTF_Font* font,
               SDL_Window* window, SDL_Gamepad*& gamepadRef,
               std::function<void(bool)> callback)
        : Gui::Dialog(renderer, textEngine, font, window, {0,0,600,350}, "", "", ""),
          gamepad(gamepadRef),
          onAnswer(std::move(callback)) {
        setShowDefaultButtons(false);
    }

    void onOpen() override {
        int winW, winH;
        SDL_GetWindowSize(window, &winW, &winH);

        const float dlgW = 600.0f, dlgH = 350.0f;
        const float margin = 40.0f;
        logicalRect = { (winW - dlgW) * 0.5f, winH - dlgH - margin, dlgW, dlgH };

        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<int> distA(1, 12), distB(1, 12), distX(1, 10);
        a = distA(gen);
        b = distB(gen);
        x = distX(gen);
        c = a * x + b;

        std::uniform_int_distribution<int> distLetter(0, 25);
        letter = static_cast<char>('a' + distLetter(gen));

        std::vector<int> options;
        options.push_back(x);
        while (options.size() < 4) {
            int wrong = x + (std::uniform_int_distribution<int>(-5,5)(gen));
            if (wrong != x && wrong >= 1 && wrong <= 12 &&
                std::find(options.begin(), options.end(), wrong) == options.end())
                options.push_back(wrong);
        }
        std::shuffle(options.begin(), options.end(), gen);

        answerButtons.clear();
        for (int val : options) {
            auto btn = std::make_unique<Gui::Button>(
                renderer, font, std::to_string(val),
                SDL_FPoint{0,0}, 160, 60);
            btn->onClicked = [this, val]() {
                if (onAnswer) onAnswer(val == x);
            };
            answerButtons.push_back(std::move(btn));
        }

        selectedButtonIndex = 0;
        state = DialogState::Opened;
        progress = 1.0f;
    }

    bool onHandleEvent(const SDL_Event& ev) override {
        if (state != DialogState::Opened) return false;

        if (ev.type == SDL_EVENT_KEY_DOWN) {
            switch (ev.key.key) {
                case SDLK_LEFT:  moveSelection(-1, false); return true;
                case SDLK_RIGHT: moveSelection(+1, false); return true;
                case SDLK_UP:    moveSelection(-2, false); return true;
                case SDLK_DOWN:  moveSelection(+2, false); return true;
                case SDLK_RETURN:
                case SDLK_KP_ENTER:
                    if (selectedButtonIndex >= 0 && selectedButtonIndex < (int)answerButtons.size())
                        if (answerButtons[selectedButtonIndex]->onClicked)
                            answerButtons[selectedButtonIndex]->onClicked();
                    return true;
                default: break;
            }
        }

        if (gamepad && ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
            switch (ev.gbutton.button) {
                case SDL_GAMEPAD_BUTTON_DPAD_LEFT:  moveSelection(-1, true); return true;
                case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: moveSelection(+1, true); return true;
                case SDL_GAMEPAD_BUTTON_DPAD_UP:    moveSelection(-2, true); return true;
                case SDL_GAMEPAD_BUTTON_DPAD_DOWN:  moveSelection(+2, true); return true;
                case SDL_GAMEPAD_BUTTON_SOUTH:
                    if (selectedButtonIndex >= 0 && selectedButtonIndex < (int)answerButtons.size())
                        if (answerButtons[selectedButtonIndex]->onClicked)
                            answerButtons[selectedButtonIndex]->onClicked();
                    return true;
                default: break;
            }
        }

        for (auto& btn : answerButtons) {
            if (btn->handleEvent(ev, window, 0, 0)) return true;
        }

        if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.key == SDLK_ESCAPE) {
            if (onAnswer) onAnswer(false);
            return true;
        }
        return false;
    }

    void onRender(SDL_FRect win) override {
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 180);
        SDL_RenderFillRect(renderer, &win);

        SDL_SetRenderDrawColor(renderer, 100, 100, 150, 255);
        SDL_RenderRect(renderer, &win);

        char question[128];
        snprintf(question, sizeof(question), "%d%c + %d = %d, %c = ?",
                 a, letter, b, c, letter);

        TTF_Text* text = TTF_CreateText(textEngine, font, question, 0);
        if (text) {
            TTF_SetTextColor(text, 255, 255, 255, 255);
            int tw, th;
            TTF_GetTextSize(text, &tw, &th);
            TTF_DrawRendererText(text, win.x + (win.w - tw) / 2, win.y + 20);
            TTF_DestroyText(text);
        }

        float btnW = 160, btnH = 60;
        float gapX = 30, gapY = 20;
        float totalW = 2 * btnW + gapX;
        float startX = win.x + (win.w - totalW) / 2;
        float startY = win.y + 70;

        for (int i = 0; i < 4; ++i) {
            int row = i / 2, col = i % 2;
            float x_ = startX + col * (btnW + gapX);
            float y_ = startY + row * (btnH + gapY);

            if (i == selectedButtonIndex && gamepad) {
                SDL_SetRenderDrawColor(renderer, 255, 255, 0, 200);
                SDL_FRect highlight = { x_ - 4, y_ - 4, btnW + 8, btnH + 8 };
                SDL_RenderRect(renderer, &highlight);
            }
            answerButtons[i]->setRect({x_, y_, btnW, btnH});
            answerButtons[i]->render(0, 0);
        }
    }

    void onReset() override {
        answerButtons.clear();
        selectedButtonIndex = 0;
        state = DialogState::Closed;
        progress = 0.0f;
    }

private:
    void moveSelection(int delta, bool wrap) {
        if (answerButtons.empty()) return;
        int newIdx = selectedButtonIndex + delta;
        if (wrap) {
            newIdx = (newIdx % 4 + 4) % 4;
        } else {
            newIdx = std::clamp(newIdx, 0, 3);
        }
        selectedButtonIndex = newIdx;
    }

    SDL_Gamepad*& gamepad;
    std::function<void(bool)> onAnswer;
    std::vector<std::unique_ptr<Gui::Button>> answerButtons;
    int selectedButtonIndex = 0;
    int a, b, c, x;
    char letter;
};

void GameScript::showMathDialog() {
    if (mathDialog) {
        mathDialog->open();
        isMathDialogActive = true;
        movementLocked = true;
    }
}

void GameScript::onMathAnswer(bool correct) {
    if (mathDialog) mathDialog->reset();
    isMathDialogActive = false;
    movementLocked = false;

    if (correct) {
        switch (reason) {
            case 0: startDrinking(); break;
            case 1: startEating();   break;
            case 2: break;
            case 3: break;
        }
    }
}

void GameScript::Attack() {
    if (enemyCutsceneTracks.wasFinished) return;

    auto& anim = ctx->scene->world.animation_state_pool[GameScript::challengerEntity];
    Entity ce = GameScript::challengerEntity;
    Entity ae = GameScript::approacherEntity;

    if (anim.find("active")) {
        anim.play("active", false, false);
    }

    enemyCutsceneTracks.target = ce;
    enemyCutsceneTracks.points = {
        {ctx->scene->world.position_pool[ce].x, ctx->scene->world.position_pool[ce].y},
        {ctx->scene->world.position_pool[ae].x + 100.0f, ctx->scene->world.position_pool[ae].y}
    };
    enemyCutsceneTracks.durations = {1.0f};
    enemyCutsceneTracks.Play();
}

void GameScript::startDrinking() {
    if (ctx && ctx->scene && player != (Entity)-1) {
        auto& anim = ctx->scene->world.animation_state_pool[player];
        if (anim.find("drink")) {
            ProjectScript_MIXER_PlaySound("slurp");
            anim.play("drink", true, false);
        }
    }
    isDrinking = true;
    drinkTimer = 0.0f;
    movementLocked = true;
}

void GameScript::startEating() {
    if (ctx && ctx->scene && player != (Entity)-1) {
        auto& anim = ctx->scene->world.animation_state_pool[player];
        if (anim.find("eat")) {
            ProjectScript_MIXER_PlaySound("bite");
            anim.play("eat", true, false);
        }
    }
    isEating = true;
    eatTimer = 0.0f;
    movementLocked = true;
}

void GameScript::finishEating() {
    isEating = false;
    movementLocked = false;
    foodbar.heal(WaterNFoodMaxValue);

    if (ctx && ctx->scene && player != (Entity)-1) {
        auto& anim = ctx->scene->world.animation_state_pool[player];
        anim.play("idle", true, true);
    }
}

void GameScript::finishDrinking() {
    isDrinking = false;
    movementLocked = false;
    waterbar.heal(WaterNFoodMaxValue);

    if (ctx && ctx->scene && player != (Entity)-1) {
        auto& anim = ctx->scene->world.animation_state_pool[player];
        anim.play("idle", true, true);
    }
}

// ---------------------------------------------------------------------------
// onUpdate
// ---------------------------------------------------------------------------
void GameScript::onUpdate(float dt) {
    if (!(ctx && ctx->scene) || player == (Entity)-1) return;

    vanishEffects.update(ctx->scene->world, dt);
    playerCutsceneTracks.Update(dt);
    enemyCutsceneTracks.Update(dt);

    if (enemyCutsceneTracks.finished && !enemyCutsceneTracks.wasFinished) {
        enemyCutsceneTracks.wasFinished = true;
        enemyCutScenesFinished++;

        switch (enemyCutScenesFinished) {
            case 1:
                SDL_Log("enemy start battle!");

                if (ctx && ctx->scene) {
                    auto& world = ctx->scene->world;
                    GameContext* ctxLocal = ctx;

                    ctxLocal->battleEncounter.valid = true;

                    ctxLocal->battleEncounter.approacherName =
                        (approacherEntity != (Entity)-1 && world.has_metadata[approacherEntity])
                            ? world.metadata_pool[approacherEntity].name
                            : "Player";
                    ctxLocal->battleEncounter.challengerName =
                        (challengerEntity != (Entity)-1 && world.has_metadata[challengerEntity])
                            ? world.metadata_pool[challengerEntity].name
                            : "Enemy";

                    ctxLocal->battleEncounter.approacherHealthPct = healthbar.getPercentage();
                    ctxLocal->battleEncounter.challengerHealthPct = 1.0f;

                    ctxLocal->battleEncounter.biomeTexture = "grassBackground";
                    if (approacherEntity != (Entity)-1 && world.has_position[approacherEntity]) {
                        const Biome* b = getBiomeAt(world.position_pool[approacherEntity].x,
                                                     world.position_pool[approacherEntity].y);
                        if (b) ctxLocal->battleEncounter.biomeTexture = b->textureName;
                    }

                    std::vector<Entity> carryOver = { approacherEntity, challengerEntity };
                    std::vector<Entity> carriedIds;

                    change_scene(*ctxLocal->sceneParser, *ctxLocal->scene, ctxLocal->sceneFilePath,
                                 "OpenWorld/scenes/battle.json",
                                 static_cast<void*>(ctxLocal), ctxLocal->physicsWorld,
                                 0.0f, carryOver, &carriedIds);

                    ctxLocal->battleEncounter.approacherEntity =
                        (carriedIds.size() > 0) ? carriedIds[0] : (Entity)-1;
                    ctxLocal->battleEncounter.challengerEntity =
                        (carriedIds.size() > 1) ? carriedIds[1] : (Entity)-1;
                }
                return;
        }
        return;
    }

    healthbar.update(dt);

    if (!isMathDialogActive && !isDrinking && !deathState) {
        waterbar.damage(waterDepletionRate * dt);
        if (waterbar.getCurrentVal() <= 0) {
            healthbar.damage(8.0f * dt);
        }
    }

    if (!isMathDialogActive && !isEating && !deathState) {
        foodbar.damage(foodDepletionRate * dt);
        if (foodbar.getCurrentVal() <= 0) {
            healthbar.damage(8.0f * dt);
        }
    }

    if (healthbar.getCurrentVal() <= 0 && !deathState) {
        deathState = true;
        movementLocked = true;
        if (!vanishEffects.isActive(player)) {
            vanishEffects.start(player);
        }
        return;
    }

    if (deathState) {
        if (vanishEffects.activeCount() == 0) {
            change_scene(*ctx->sceneParser, *ctx->scene, ctx->sceneFilePath,
                         "OpenWorld/scenes/losing_screen.json",
                         static_cast<void*>(ctx), ctx->physicsWorld);
        }
        return;
    }

    if (isDrinking) {
        drinkTimer += dt;
        if (drinkTimer >= drinkDuration) finishDrinking();
        return;
    }

    if (isEating) {
        eatTimer += dt;
        if (eatTimer >= eatDuration) finishEating();
        return;
    }

    if (isInPuddle && waterbar.getPercentage() <= 0.3f && !isMathDialogActive) {
        reason = 0;
        showMathDialog();
        movementLocked = true;
        return;
    }

    if (isInCombat) {
        movementLocked = true;
        return;
    }

    if (!movementLocked) {
        checkCollisions(dt);
        checkContacts(dt);

        float dx = 0.0f, dy = 0.0f;

        if (knockbackTimer > 0.0f) {
            knockbackTimer -= dt;
        } else {
            const bool* keys = SDL_GetKeyboardState(nullptr);
            if (keys[SDL_SCANCODE_A]) dx -= 1.0f;
            if (keys[SDL_SCANCODE_D]) dx += 1.0f;
            if (keys[SDL_SCANCODE_W]) dy -= 1.0f;
            if (keys[SDL_SCANCODE_S]) dy += 1.0f;

            if (ctx->gamepad) {
                float deadzone = 0.2f;
                float gx = SDL_GetGamepadAxis(ctx->gamepad, SDL_GAMEPAD_AXIS_LEFTX) / 32767.0f;
                float gy = SDL_GetGamepadAxis(ctx->gamepad, SDL_GAMEPAD_AXIS_LEFTY) / 32767.0f;
                if (std::fabs(gx) > deadzone) dx += gx;
                if (std::fabs(gy) > deadzone) dy += gy;
            }

            if (dx != 0.0f || dy != 0.0f) {
                float len = std::sqrt(dx * dx + dy * dy);
                if (len > 1.0f) { dx /= len; dy /= len; }
            }
        }

        if (ctx->scene->world.has_animation_state[player]) {
            auto& anim = ctx->scene->world.animation_state_pool[player];
            if (knockbackTimer <= 0.0f) {
                if (dx != 0.0f || dy != 0.0f) {
                    if (dx > 0.0f) {
                        if (anim.activeName() != "walk") anim.play("walk", true);
                    } else if (dx < 0.0f) {
                        if (anim.activeName() != "walk-flip") anim.play("walk-flip", true);
                    } else {
                        if (anim.activeName() != "walk" && anim.activeName() != "walk-flip")
                            anim.play("walk", true);
                    }
                } else {
                    if (anim.activeName() != "idle") anim.play("idle", true);
                }
            }
        }

        if (ctx->physicsWorld &&
            ctx->scene->world.has_physics_body[player] &&
            b2Body_IsValid(ctx->scene->world.physics_body_pool[player].bodyId))
        {
            if (knockbackTimer <= 0.0f) {
                constexpr float ppm = Physics::PIXELS_PER_METER;
                b2Body_SetLinearVelocity(
                    ctx->scene->world.physics_body_pool[player].bodyId,
                    b2Vec2{ dx * moveSpeed / ppm, dy * moveSpeed / ppm });
            }
        }

        ctx->camera.centerOnEntity(ctx->scene->world.position_pool[player],
            ctx->scene->world.rectangle_shape_pool[player].w,
            ctx->scene->world.rectangle_shape_pool[player].h);

        int winW, winH;
        SDL_GetWindowSize(ctx->window, &winW, &winH);
        ctx->camera.setupForCanvas(0.0f, 0.0f, (float)winW, (float)winH);
        ctx->camera.clampToBounds(winW, winH);
    }
}

// ---------------------------------------------------------------------------
// onDraw / onEvent / onEnd
// ---------------------------------------------------------------------------
void GameScript::onDraw() {
    if (ctx) {
        vanishEffects.render(ctx->renderer, ctx->scene->world, ctx->camera);
    }
    if (ctx && player != (Entity)-1 && ctx->scene->world.has_position[player]) {
        SDL_FPoint playerScreen = ctx->camera.worldToScreen(
            ctx->scene->world.position_pool[player].x,
            ctx->scene->world.position_pool[player].y);

        if (!vanishEffects.isActive(player)) {
            float uiScale = Engine::FrameAutoScale(ctx->renderer);

            waterbar.render(ctx->renderer, playerScreen.x, playerScreen.y + waterbarOffsetY * uiScale);
            foodbar.render (ctx->renderer, playerScreen.x, playerScreen.y + foodbarOffsetY  * uiScale);

            float iconSize = 26.0f * uiScale;
            float scaledBarOffsetX = barOffsetX * uiScale;

            SDL_FRect destRect1 = {playerScreen.x - scaledBarOffsetX, playerScreen.y + waterbarOffsetY * uiScale, iconSize, iconSize};
            SDL_RenderTexture(ctx->renderer, ctx->waterbarIcon, &barIconsrcRect, &destRect1);

            SDL_FRect destRect2 = {playerScreen.x - scaledBarOffsetX, playerScreen.y + foodbarOffsetY * uiScale, iconSize, iconSize};
            SDL_RenderTexture(ctx->renderer, ctx->foodbarIcon, &barIconsrcRect, &destRect2);

            SDL_FRect destRect3 = {playerScreen.x - scaledBarOffsetX, playerScreen.y + healthbarOffsetY * uiScale, iconSize, iconSize};
            SDL_RenderTexture(ctx->renderer, ctx->healthbarIcon, &barIconsrcRect, &destRect3);
        }
    }

    if (mathDialog && isMathDialogActive) {
        mathDialog->render();
    }
}

void GameScript::onEvent(const SDL_Event& e) {
    if (isMathDialogActive && mathDialog) {
        mathDialog->handleEvent(e);
    }
}

void GameScript::onEnd() {
    if (!(ctx && ctx->scene)) return;

    std::string worldFilePath = ctx->sceneFilePath;
    size_t dot = worldFilePath.rfind('.');
    if (dot != std::string::npos) {
        worldFilePath = worldFilePath.substr(0, dot) + ".world";
    } else {
        worldFilePath += ".world";
    }

#ifndef __EMSCRIPTEN__
    WorldBinary::save(worldFilePath, ctx->scene->world, decorationEntities,
                      ctx->scene->areBiomesAndEntitiesGenerated, ctx->scene->projectRoot);
#endif

    mathDialog.reset();
    saveUserProgress(userProgress, "OpenWorld/userdata/userdata.json");
}

// =============================================================================
// SDL3 callback entry points
//
// SDL_MAIN_USE_CALLBACKS (defined at the very top) makes SDL provide the
// real main()/WinMain that drives these four callbacks. On Emscripten this
// is what wires the loop into requestAnimationFrame; on desktop it wraps
// them in SDL's internal event-pump + frame-tick loop.
//
// All previous stack-resident state (SceneParser, Scene, GameContext) moves
// into AppState, which is heap-allocated in SDL_AppInit and freed in
// SDL_AppQuit. The four callbacks share it via the appstate pointer.
// =============================================================================
struct AppState {
    SDL_Window*     window     = nullptr;
    SDL_Renderer*   renderer   = nullptr;
    TTF_TextEngine* textEngine = nullptr;
    TTF_Font*       gameFont   = nullptr;
    TTF_Font*       mathFont   = nullptr;

    // Declaration order matters: destruction runs in reverse, so ctx is
    // released first, then scene, then parser. ctx holds pointers into
    // scene/parser but doesn't own them.
    std::unique_ptr<SceneParser>  parser;
    std::unique_ptr<Scene>        scene;
    std::unique_ptr<GameContext>  ctx;

    Uint64 lastTime = 0;
};

SDL_AppResult SDL_AppInit(void** appstate, int argc, char* argv[]) {
    (void)argc; (void)argv;

    AppState* s = new AppState();
    *appstate = s;

    const float windowWidth  = 1600.0f;
    const float windowHeight = 900.0f;

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
        std::cerr << "SDL_Init failed: " << SDL_GetError() << "\n";
        return SDL_APP_FAILURE;
    }
    if (!TTF_Init()) {
        std::cerr << "TTF_Init failed: " << SDL_GetError() << "\n";
        return SDL_APP_FAILURE;
    }
    if (!MIX_Init()) {
        std::cerr << "MIX_Init failed: " << SDL_GetError() << "\n";
        return SDL_APP_FAILURE;
    }

    s->window = SDL_CreateWindow("Open World", windowWidth, windowHeight, SDL_WINDOW_RESIZABLE);
    s->renderer = SDL_CreateRenderer(s->window, nullptr);

    Engine::SetAutoScaleReference(1280.0f, 720.0f);
    Engine::SetAutoScaleEnabled(true);

    if (!s->window || !s->renderer) {
        std::cerr << "Window/Renderer creation failed\n";
        return SDL_APP_FAILURE;
    }
    if (!SDL_SetRenderVSync(s->renderer, 1)) {
        std::cerr << "[Warning] SDL_SetRenderVSync failed: " << SDL_GetError() << "\n";
    }

    g_resources.TextureManager.SetRenderer(s->renderer);
    s->textEngine = TTF_CreateRendererTextEngine(s->renderer);

    ProjectScript_TTF_LoadFont("gameFont", "OpenWorld/assets/fonts/fredoka.ttf", 30);
    s->gameFont = ProjectScript_TTF_GetFont("gameFont");

    ProjectScript_TTF_LoadFont("mathFont", "OpenWorld/assets/fonts/cmu.ttf", 40);
    s->mathFont = ProjectScript_TTF_GetFont("mathFont");

    const std::string sceneFilePath = "OpenWorld/scenes/main_menu.json";

    s->parser = std::make_unique<SceneParser>(s->renderer, s->textEngine, s->gameFont, s->window);
    s->scene  = std::make_unique<Scene>(s->parser->ProjectScript_loadFromFile(sceneFilePath));

    if (!s->scene->scriptValid) {
        std::cerr << "[Warning] Scene script validation failed - running anyway.\n";
    }

    // ---- Textures -------------------------------------------------------
    ProjectScript_IMG_LoadTexture("grassBackground",     "OpenWorld/assets/textures/grassBackground.svg");
    ProjectScript_IMG_LoadTexture("battleBackgroundGrass","OpenWorld/assets/textures/battleBackgroundGrass.svg");
    ProjectScript_IMG_LoadTexture("snowBackground",      "OpenWorld/assets/textures/snowBackground.svg");
    ProjectScript_IMG_LoadTexture("desertBackground",    "OpenWorld/assets/textures/dessertBackground.svg");
    ProjectScript_IMG_LoadTexture("healthbarIcon",       "OpenWorld/assets/textures/healthbarIcon.svg");
    ProjectScript_IMG_LoadTexture("foodbarIcon",         "OpenWorld/assets/textures/foodbarIcon.svg");
    ProjectScript_IMG_LoadTexture("battleScar",          "OpenWorld/assets/textures/battleScar.svg");
    ProjectScript_IMG_LoadTexture("path",                "OpenWorld/assets/textures/path.svg");
    ProjectScript_IMG_LoadTexture("path90deg",           "OpenWorld/assets/textures/path90deg.svg");
    ProjectScript_IMG_LoadTexture("GamePadCursorIcon",   "OpenWorld/assets/textures/GamepadCursor.svg");
    ProjectScript_IMG_LoadTexture("MathHorseMan_BluePulse","OpenWorld/assets/textures/BluePulse_MathHorsemen.svg");
    ProjectScript_IMG_LoadTexture("AttackCard",          "OpenWorld/assets/textures/AttackCard.svg");
    ProjectScript_IMG_LoadTexture("AttackCardHovered",   "OpenWorld/assets/textures/AttackCardHovered.svg");
    ProjectScript_IMG_LoadTexture("ShieldCard",          "OpenWorld/assets/textures/ShieldCard.svg");
    ProjectScript_IMG_LoadTexture("ShieldCardHovered",   "OpenWorld/assets/textures/ShieldCardHovered.svg");
    ProjectScript_IMG_LoadTexture("ShieldCardDisabled",  "OpenWorld/assets/textures/ShieldCardDisabled.svg");

    // ---- Audio ----------------------------------------------------------
    ProjectScript_MIXER_LoadSound("BtnPress",  "OpenWorld/assets/audio/BtnPress.wav", false);
    g_resources.AudioManager.CreateMixerDevice();

    ProjectScript_MIXER_LoadSound("main",       "OpenWorld/assets/audio/Menu Theme.wav", true);
    ProjectScript_MIXER_LoadSound("mystery_tower","OpenWorld/assets/audio/Dark Theme.wav", true);
    ProjectScript_MIXER_LoadSound("fight_theme","OpenWorld/assets/audio/Battle Theme.wav", true);
    ProjectScript_MIXER_LoadSound("activated",  "OpenWorld/assets/audio/Enemy Encounter.wav", false);
    ProjectScript_MIXER_LoadSound("punch",      "OpenWorld/assets/audio/Punch.wav", false);
    ProjectScript_MIXER_LoadSound("water",      "OpenWorld/assets/audio/water.wav", false);
    ProjectScript_MIXER_LoadSound("heartbeat",  "OpenWorld/assets/audio/heartbeat.wav", false);
    ProjectScript_MIXER_LoadSound("slurp",      "OpenWorld/assets/audio/slurp.wav", false);
    ProjectScript_MIXER_LoadSound("pain",       "OpenWorld/assets/audio/pain.wav", false);
    ProjectScript_MIXER_LoadSound("bite",       "OpenWorld/assets/audio/bite.wav", false);

    // ---- GameContext ----------------------------------------------------
    s->ctx = std::make_unique<GameContext>();
    GameContext& ctx = *s->ctx;

    ctx.renderer      = s->renderer;
    ctx.textEngine    = s->textEngine;
    ctx.window        = s->window;
    ctx.scene         = s->scene.get();
    ctx.sceneParser   = s->parser.get();
    ctx.sceneFilePath = sceneFilePath;

    ctx.healthbarIcon = ProjectScript_IMG_GetTexture("healthbarIcon");
    ctx.foodbarIcon   = ProjectScript_IMG_GetTexture("foodbarIcon");
    ctx.waterbarIcon  = ProjectScript_IMG_GetTexture("waterbarIcon");

    {
        int numGamepads = 0;
        SDL_JoystickID* gamepadIDs = SDL_GetGamepads(&numGamepads);
        if (gamepadIDs && numGamepads > 0) {
            ctx.gamepad = SDL_OpenGamepad(gamepadIDs[0]);
        }
        SDL_free(gamepadIDs);
    }

    if (!s->scene->script) {
        std::cerr << "[Warning] Scene '" << s->scene->name
                  << "' has no active script (script_attached='"
                  << s->scene->scriptAttached
                  << "') -- running with no game logic.\n";
    } else {
        s->scene->script->setContext(&ctx);
    }

    ctx.physicsWorld = new Physics::PhysicsWorld(0.0f);

    if (s->scene->script) s->scene->script->onStart();

    s->lastTime = SDL_GetTicks();
    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent(void* appstate, SDL_Event* event) {
    AppState* s = static_cast<AppState*>(appstate);
    if (!s || !s->ctx || !s->window) return SDL_APP_FAILURE;

    GameContext& ctx = *s->ctx;

    // Quit / ESC terminate the app. SDL will call SDL_AppQuit for us.
    if (event->type == SDL_EVENT_QUIT) return SDL_APP_SUCCESS;
    if (event->type == SDL_EVENT_KEY_DOWN && event->key.key == SDLK_ESCAPE) return SDL_APP_SUCCESS;

    if (ctx.scene && ctx.scene->script) {
        ctx.scene->script->onEvent(*event);
    }
    for (auto& elem : ctx.scene->guiElements) {
        elem->handleEvent(*event, s->window, 0.0f, 0.0f);
    }

    if (event->type == SDL_EVENT_GAMEPAD_ADDED && !ctx.gamepad) {
        ctx.gamepad = SDL_OpenGamepad(event->gdevice.which);
    } else if (event->type == SDL_EVENT_GAMEPAD_REMOVED && ctx.gamepad &&
               SDL_GetGamepadID(ctx.gamepad) == event->gdevice.which) {
        SDL_CloseGamepad(ctx.gamepad);
        ctx.gamepad = nullptr;
    }

    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void* appstate) {
    AppState* s = static_cast<AppState*>(appstate);
    if (!s || !s->ctx || !s->renderer || !s->window) return SDL_APP_FAILURE;

    GameContext& ctx = *s->ctx;

    Uint64 now = SDL_GetTicks();
    float dt = (float)(now - s->lastTime) / 1000.0f;
    s->lastTime = now;
    if (dt > 0.1f) dt = 0.1f;

    if (ctx.scene && ctx.scene->script) {
        ctx.scene->script->onUpdate(dt);
    }

    StepPhysicsAndSync(ctx, dt);
    animation_system(ctx.scene->world, dt);

    // Gamepad-driven menu cursor when running a non-GameScript scene.
    if (ctx.gamepad) {
        GameScript* gs = ActiveGameScript(ctx);
        if (!gs) {
            float deadzone = 0.2f;
            float ax = SDL_GetGamepadAxis(ctx.gamepad, SDL_GAMEPAD_AXIS_LEFTX) / 32767.0f;
            float ay = SDL_GetGamepadAxis(ctx.gamepad, SDL_GAMEPAD_AXIS_LEFTY) / 32767.0f;
            if (std::fabs(ax) < deadzone) ax = 0.0f;
            if (std::fabs(ay) < deadzone) ay = 0.0f;

            const float cursorSpeed = 500.0f;
            ctx.gamepadCursorX += ax * cursorSpeed * dt;
            ctx.gamepadCursorY += ay * cursorSpeed * dt;

            int winW, winH;
            SDL_GetWindowSize(s->window, &winW, &winH);
            ctx.gamepadCursorX = std::clamp(ctx.gamepadCursorX, 0.0f, (float)winW);
            ctx.gamepadCursorY = std::clamp(ctx.gamepadCursorY, 0.0f, (float)winH);

            bool confirmDown = SDL_GetGamepadButton(ctx.gamepad, SDL_GAMEPAD_BUTTON_SOUTH) != 0;
            for (auto& elem : ctx.scene->guiElements) {
                elem->handleGamepad(ctx.gamepadCursorX, ctx.gamepadCursorY,
                                    0.0f, 0.0f, s->window,
                                    confirmDown, ctx.confirmDownLastFrame);
            }
            ctx.confirmDownLastFrame = confirmDown;
        } else {
            ctx.confirmDownLastFrame = false;
        }
    } else {
        ctx.confirmDownLastFrame = false;
    }

    RenderFrame(s->renderer, s->window, ctx);
    return SDL_APP_CONTINUE;
}

void SDL_AppQuit(void* appstate, SDL_AppResult result) {
    (void)result;

    AppState* s = static_cast<AppState*>(appstate);
    if (!s) return;

    // 1. End the running script while ctx/scene/parser are still alive.
    if (s->ctx) {
        GameContext& ctx = *s->ctx;

        if (ctx.scene && ctx.scene->script) {
            ctx.scene->script->onEnd();
        }

        if (ctx.gamepad) {
            SDL_CloseGamepad(ctx.gamepad);
            ctx.gamepad = nullptr;
        }
        if (ctx.physicsWorld) {
            delete ctx.physicsWorld;
            ctx.physicsWorld = nullptr;
        }
        s->ctx.reset();   // ctx first (holds pointers into scene/parser)
    }

    // 2. Fonts, textures, text engine, renderer, window.
    if (s->textEngine) {
        TTF_DestroyRendererTextEngine(s->textEngine);
        s->textEngine = nullptr;
    }
    ProjectScript_TTF_Clear();
    ProjectScript_IMG_Clear();

    s->scene.reset();
    s->parser.reset();

    if (s->renderer) { SDL_DestroyRenderer(s->renderer); s->renderer = nullptr; }
    if (s->window)   { SDL_DestroyWindow(s->window);     s->window   = nullptr; }

    delete s;

    TTF_Quit();
    MIX_Quit();
    SDL_Quit();
}