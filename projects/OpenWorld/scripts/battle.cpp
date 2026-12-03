#include "battle.h"

// Registers BattleScript under the key "battle", matching the stem of
// battle.json's script_attached ("OpenWorld/scripts/battle.cpp" -> "battle")
// — the same convention GameScript ("game") and MainMenuScript ("main_menu")
// already use. This is what lets battle.json resolve to this class purely
// through ScriptRegistry, with nothing in engine.h needing to know
// BattleScript exists.
REGISTER_SCRIPT(BattleScript, "battle")


// global float window dimensions
float w = 0.0f;
float h = 0.0f;
float uiScale = 0.0f;

namespace {
    constexpr float kBarWidth   = 220.0f;
    constexpr float kBarHeight  = 22.0f;
    constexpr float kBarYFrac   = 0.6f;
    constexpr float kSideMargin = 200.0f;
    constexpr float kNameGap    = 26.0f;

    // Reference-resolution dimensions of the math dialog, in the SAME
    // 1280x720 space every other magic number in this file is authored
    // against. Everything is multiplied by UiScale at render time.
    //
    // Dialog is anchored at the CENTER of the window (both axes) -- the
    // user asked for this to keep it away from the combatants, which sit
    // lower and off to the sides.
    constexpr float kDlgW        = 500.0f;
    constexpr float kDlgH        = 210.0f;
    constexpr float kBtnW        = 140.0f;
    constexpr float kBtnH        = 50.0f;
    constexpr float kBtnGapX     = 20.0f;
    constexpr float kBtnGapY     = 15.0f;
    constexpr float kQuestionY   = 15.0f;
    constexpr float kBtnStartY   = 60.0f;

    float UiScale(float windowW, float windowH) {
        return Engine::ComputeAutoScaleFromSize((int)windowW, (int)windowH);
    }

    // --- Card press feedback ------------------------------------------------
    enum CardIndex { CARD_ATTACK = 0, CARD_SHIELD = 1, CARD_COUNT = 2 };
    constexpr const char* kCardBaseTex[CARD_COUNT] = { "AttackCard", "ShieldCard" };

    constexpr float kPressGrow     = 0.10f;
    constexpr float kPressDuration = 0.08f;

    // --- Defend card gating -------------------------------------------------
    // Healing restores kHealAmount HP, so the defend card only does anything
    // once the player is missing at least that much (<= 90 out of 100). It is
    // disabled at 100 AND at 91-99, since a heal there would be wasted.
    // Every place that cares (reveal texture, hover, press, click, heal) goes
    // through CanDefend() so they can never disagree.
    constexpr float kMaxHealth  = 100.0f;
    constexpr float kHealAmount = 10.0f;

    inline bool CanDefend(const Tools::Healthbar& hp) {
        // Tiny epsilon: starting health can come from a float percentage
        // ((1.0f - pct) * 100), so "exactly 90" may land a hair above 90.
        return hp.getCurrentVal() <= (kMaxHealth - kHealAmount) + 0.01f;
    }

    struct CardPressFx {
        float amount = 0.0f;
        bool  held   = false;

        void update(float dt) {
            const float target = held ? 1.0f : 0.0f;
            const float step   = dt / kPressDuration;
            if (amount < target)      amount = std::min(amount + step, target);
            else if (amount > target) amount = std::max(amount - step, target);
        }
        float scale() const {
            const float t = amount * amount * (3.0f - 2.0f * amount);
            return 1.0f + kPressGrow * t;
        }
    };

    // --- Math dialog (copied from game.cpp's MathDialog, scaled) ------------
    class BattleMathDialog : public Gui::Dialog {
    public:
        BattleMathDialog(SDL_Renderer* renderer, TTF_TextEngine* textEngine, TTF_Font* font,
                   SDL_Window* window, SDL_Gamepad*& gamepadRef, std::function<void(bool)> callback)
            : Gui::Dialog(renderer, textEngine, font, window, {0,0,600,350},
                          "", "", ""),
              gamepad(gamepadRef),
              onAnswer(std::move(callback)) {
            setShowDefaultButtons(false);
        }

        void onOpen() override {
            int winW, winH;
            SDL_GetWindowSize(window, &winW, &winH);
            const float s = UiScale((float)winW, (float)winH);

            // Centered on both axes.
            const float dlgW = kDlgW * s, dlgH = kDlgH * s;
            logicalRect = { (winW - dlgW) * 0.5f, (winH - dlgH) * 0.5f, dlgW, dlgH };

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
                    SDL_FPoint{0,0}, kBtnW * s, kBtnH * s);
                btn->onClicked = [this, val]() {
                    if (onAnswer) onAnswer(val == x);
                };
                answerButtons.push_back(std::move(btn));
            }

            selectedButtonIndex = 0;
            state = DialogState::Opened;
            progress = 1.0f;
        };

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
        };

        void onRender(SDL_FRect /*win*/) override {
            int winW, winH;
            SDL_GetWindowSize(window, &winW, &winH);
            const float s = UiScale((float)winW, (float)winH);

            const float dlgW = kDlgW * s, dlgH = kDlgH * s;
            SDL_FRect win = { (winW - dlgW) * 0.5f, (winH - dlgH) * 0.5f, dlgW, dlgH };
            logicalRect = win;

            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 180);
            SDL_RenderFillRect(renderer, &win);

            SDL_SetRenderDrawColor(renderer, 100, 100, 150, 255);
            SDL_RenderRect(renderer, &win);

            char question[128];
            snprintf(question, sizeof(question), "%d%c + %d = %d, %c = ?", a, letter, b, c, letter);
            SDL_Surface* qsurf = TTF_RenderText_Blended(font, question, 0, {255, 255, 255, 255});
            if (qsurf) {
                SDL_Texture* qtex = SDL_CreateTextureFromSurface(renderer, qsurf);
                if (qtex) {
                    const float qw = qsurf->w * s, qh = qsurf->h * s;
                    SDL_FRect qdst = {
                        win.x + (win.w - qw) * 0.5f,
                        win.y + kQuestionY * s,
                        qw,
                        qh
                    };
                    SDL_RenderTexture(renderer, qtex, nullptr, &qdst);
                    SDL_DestroyTexture(qtex);
                }
                SDL_DestroySurface(qsurf);
            }

            const float btnW = kBtnW * s, btnH = kBtnH * s;
            const float gapX = kBtnGapX * s, gapY = kBtnGapY * s;
            const float totalW = 2 * btnW + gapX;
            const float startX = win.x + (win.w - totalW) * 0.5f;
            const float startY = win.y + kBtnStartY * s;

            for (int i = 0; i < 4; ++i) {
                int row = i / 2, col = i % 2;
                float x = startX + col * (btnW + gapX);
                float y = startY + row * (btnH + gapY);

                if (i == selectedButtonIndex && gamepad) {
                    SDL_SetRenderDrawColor(renderer, 255, 255, 0, 200);
                    SDL_FRect highlight = { x - 4*s, y - 4*s, btnW + 8*s, btnH + 8*s };
                    SDL_RenderRect(renderer, &highlight);
                }

                answerButtons[i]->setRect({x, y, btnW, btnH});
                answerButtons[i]->render(0, 0);
            }
        };

        void onReset() override {
            answerButtons.clear();
            selectedButtonIndex = 0;
            state = DialogState::Closed;
            progress = 0.0f;
        };

    private:
        void moveSelection(int delta, bool wrap) {
            if (answerButtons.empty()) return;
            int newIdx = selectedButtonIndex + delta;
            if (wrap) newIdx = (newIdx % 4 + 4) % 4;
            else newIdx = std::clamp(newIdx, 0, 3);
            selectedButtonIndex = newIdx;
        }

        SDL_Gamepad*& gamepad;
        std::function<void(bool)> onAnswer;
        std::vector<std::unique_ptr<Gui::Button>> answerButtons;
        int selectedButtonIndex = 0;
        int a, b, c, x;
        char letter;
    };
}



std::array<Entity, 3> powerupEntities;
std::array<Entity, 3> woundedEntities;   // [0] = approacher scar, [1] = challenger scar
std::array<Entity, 2> optionEntities;
std::array<Entity, 1> optionInfoEntities;

CardPressFx cardFx[CARD_COUNT];
int pressedCard = -1;
int hoveredCard = -1;   // re-derived every frame in onUpdate()


bool enemyAttackStarted = false;
bool attackStarted = false;
bool bluePulseCreated = false;
bool shownOption1 = false;
bool shownOption2 = false;
bool showOptionTitle = false;
bool battle_idle = true;

bool battleIdleAnimStarted = false;
bool attackAnimTriggered = false;
bool enemyAttackAnimTriggered = false;

bool PlayerArrowCreated = false;

bool needRepopOptions = false;

bool retractingOptions = false;
int  retractStage = 0;
bool optionsHidden = false;
bool isMathDialogActive = false;

// True while the current round was started from the DEFEND card. The retract +
// math-question flow is shared with Attack; this flag only changes what a
// CORRECT answer does (heal instead of firing the arrow). A wrong answer is
// identical in both modes: the enemy attacks as usual.
bool pendingHeal = false;
std::unique_ptr<BattleMathDialog> mathDialog;

// --- Per-round one-shot guards -------------------------------------------
// The reveal and retract state machines advance one stage per
// playerDecisionTracks completion event. Without a hard "we're done" flag,
// ANY callback that re-fires the track's finish (or flips needRepopOptions
// from a per-frame animation callback -- see the enemy-attack note below)
// would restart the whole sequence. These flags latch the state machines
// shut once they reach their terminal stage; both are cleared only in
// onStart() and in the needRepopOptions handler (i.e. once per round).
bool battleRevealComplete  = false;
bool battleRetractComplete = false;

// One-shot guards for the two impact callbacks that flip needRepopOptions.
// The enemy side is the important one: the approacher's hurt animation can
// have its onAllLoopsCompleted callback invoked on EVERY frame after the
// clip finishes, and each fire was setting needRepopOptions = true -- which
// the very next onUpdate() consumed by resetting shownOption1/2 and
// showOptionTitle back to false, re-triggering the whole option reveal,
// re-shocking the gamepad every frame, and crashing. Latching here means
// each impact resolves exactly once per round.
bool playerArrowHitResolved  = false;
bool enemyAttackHitResolved  = false;

// Tiny helper: clear the two per-segment one-shot flags on a CutsceneTrack
// BEFORE re-issuing its points/durations and calling Play(). Relying on
// Play() alone to clear these was the source of the "sometimes the option
// fly-in replays" bug: the finish event could be observed twice (once from
// the previous segment's stale finished=true, once from the new segment
// actually completing) if Play() didn't clear both flags atomically.
//
// This helper deliberately does NOT touch points/durations/target, so call
// sites keep using the original brace-init assignment style that
// CutsceneTrack's fields actually accept (a generic vector parameter here
// does not convert to CutsceneTrack's points type).
static inline void ResetTrackFlags(Tools::CutsceneTrack& track) {
    track.finished    = false;
    track.wasFinished = false;
}

// --- Card interaction helpers ------------------------------------------------
// Defined in this file, further down.
SDL_FRect CardRect(GameContext& ctx, Entity e, const char* baseTexture);

// The ONE predicate for "can the player hover / press / click this card right
// now". Shared by the event handler and the per-frame texture sync so the two
// can never disagree about whether a card is live.
static bool CardInteractive(int i, bool decisionTrackIdle, const Tools::Healthbar& playerHp) {
    if (i < 0 || i >= CARD_COUNT) return false;
    if (optionEntities[i] == (Entity)-1) return false;
    if (!showOptionTitle || !decisionTrackIdle) return false;
    if (retractingOptions || optionsHidden) return false;
    if (i == CARD_SHIELD && !CanDefend(playerHp)) return false;
    return true;
}

// Which texture a card should be showing. The hover art for the defend card is
// only used if it's actually loaded -- CardRect() returns an empty rect for a
// missing texture, so blindly swapping to a name that doesn't exist would make
// the card vanish under the cursor.
static const char* CardTextureName(int card, bool hovered, bool enabled) {
    switch (card) {
        case CARD_ATTACK:
            return hovered ? "AttackCardHovered" : "AttackCard";
        case CARD_SHIELD:
            if (!enabled) return "ShieldCardDisabled";
            if (hovered && ProjectScript_IMG_GetTexture("ShieldCardHovered")) return "ShieldCardHovered";
            return "ShieldCard";
        default:
            return "";
    }
}

// Which (interactive) card is under this point, or -1.
static int CardAtPoint(GameContext& ctx, float mx, float my,
                       bool decisionTrackIdle, const Tools::Healthbar& playerHp) {
    const SDL_FPoint p = { mx, my };
    for (int i = 0; i < CARD_COUNT; ++i) {
        if (!CardInteractive(i, decisionTrackIdle, playerHp)) continue;
        const SDL_FRect r = CardRect(ctx, optionEntities[i], kCardBaseTex[i]);
        if (SDL_PointInRectFloat(&p, &r)) return i;
    }
    return -1;
}

void BattleScript::onStart() {
    if (!ctx) return;

    elapsed = 0.0f;
    SDL_Log("[BattleScript] onStart");

    bluePulseCreated = false;
    attackStarted = false;
    enemyAttackStarted = false;
    shownOption1 = false;
    shownOption2 = false;
    showOptionTitle = false;
    battle_idle = true;
    battleIdleAnimStarted = false;
    attackAnimTriggered = false;
    enemyAttackAnimTriggered = false;
    retractingOptions = false;
    retractStage = 0;
    optionsHidden = false;
    isMathDialogActive = false;
    pendingHeal = false;

    PlayerArrowCreated = false;
    playerAttackTracksFinished = 0;
    needRepopOptions = false;

    // Per-round one-shots.
    battleRevealComplete    = false;
    battleRetractComplete   = false;
    playerArrowHitResolved  = false;
    enemyAttackHitResolved  = false;

    playerAttackTracks.finished    = false;
    playerAttackTracks.wasFinished = false;
    enemyPowerupTracks.finished    = false;
    enemyPowerupTracks.wasFinished = false;
    playerDecisionTracks.finished    = false;
    playerDecisionTracks.wasFinished = false;

    powerupEntities[0] = (Entity)-1;
    powerupEntities[1] = (Entity)-1;
    powerupEntities[2] = (Entity)-1;
    woundedEntities[0] = (Entity)-1;
    woundedEntities[1] = (Entity)-1;
    woundedEntities[2] = (Entity)-1;
    optionEntities[0] = (Entity)-1;
    optionEntities[1] = (Entity)-1;
    optionInfoEntities[0] = (Entity)-1;

    cardFx[CARD_ATTACK] = {};  cardFx[CARD_SHIELD] = {};
    pressedCard = -1;
    hoveredCard = -1;

    leftName  = "Destined";
    rightName = "Enemy";
    backdropBiomeTexture = "grassBackground";
    leftHealthbar  = Tools::Healthbar(kMaxHealth, kBarWidth, kBarHeight);
    rightHealthbar = Tools::Healthbar(kMaxHealth, kBarWidth, kBarHeight);

    if (ctx->battleEncounter.valid) {
        const auto& info = ctx->battleEncounter;

        if (!info.approacherName.empty()) leftName  = info.approacherName;
        if (!info.challengerName.empty()) rightName = info.challengerName;

        float approacherPct = std::clamp(info.approacherHealthPct, 0.0f, 1.0f);
        float challengerPct = std::clamp(info.challengerHealthPct, 0.0f, 1.0f);

        leftHealthbar.damage((1.0f - approacherPct) * kMaxHealth);
        rightHealthbar.damage((1.0f - challengerPct) * kMaxHealth);

        if (!info.biomeTexture.empty()) backdropBiomeTexture = info.biomeTexture;

        ctx->battleEncounter.valid = false;
    }

    ECSWorld* cutsceneWorld = &ctx->scene->world;
    enemyPowerupTracks.world = cutsceneWorld;
    playerDecisionTracks.world = cutsceneWorld;
    playerAttackTracks.world = cutsceneWorld;

    mathDialog = std::make_unique<BattleMathDialog>(
        ctx->renderer,
        ctx->textEngine,
        ProjectScript_TTF_GetFont("mathFont"),
        ctx->window,
        ctx->gamepad,
        [this](bool correct) {
            if (mathDialog) mathDialog->reset();
            isMathDialogActive = false;

            // Consume the mode flag up front so it can never leak into the
            // next round, whichever way this one goes.
            const bool defendRound = pendingHeal;
            pendingHeal = false;

            if (correct && defendRound) {
                // Correct answer on the defend card: heal, then bring the
                // options back. No attack animation this round. The result
                // text also holds the reveal back for a moment (the reveal
                // waits for animatedTextSystem to be empty), so the heal
                // registers before the cards slide back in.
                leftHealthbar.heal(kHealAmount);
                
                // spawnBottomBarText(w, h, "Healed +10 HP", 1.5f,
                //                    {130, 255, 150, 255}, {0, 0, 0, 180});
                needRepopOptions = true;
            } else if (correct) {
                PlayerArrowCreated         = false;
                playerAttackTracksFinished = 0;
                playerAttackTracks.finished    = false;
                playerAttackTracks.wasFinished = false;
                powerupEntities[1] = (Entity)-1;

                // Re-arm the arrow-impact one-shot for this round.
                playerArrowHitResolved = false;

                attackAnimTriggered = false;
                attackStarted = true;
            } else {
                // Wrong answer -- in attack AND defend mode. The enemy
                // attacks as usual (no heal is granted).
                bluePulseCreated            = false;
                enemyPowerupTracksFinished  = 0;
                enemyPowerupTracks.finished    = false;
                enemyPowerupTracks.wasFinished = false;
                powerupEntities[0] = (Entity)-1;

                // Re-arm the enemy-impact one-shot for this round.
                enemyAttackHitResolved = false;

                enemyAttackAnimTriggered = false;
                enemyAttackStarted = true;
            }
        }
    );

    g_resources.AudioManager.PlaySong("fight_theme", true, 0.5f, 0.75f);
    hasShownClashText = false;
}


void BattleScript::spawnContenderClash(float screenW, float screenH, const std::string& text) {
    Tools::AnimatedText at;
    at.text = text;
    at.totalDuration = 2.5f;
    at.popInDuration = 0.5f;
    at.holdDuration = 1.0f;
    at.driftDuration = 1.0f;

    at.startPos = {screenW + 400.0f, screenH * 0.5f};
    at.holdPos  = {screenW * 0.5f, screenH * 0.5f};
    at.endPos   = {-400.0f, screenH * 0.5f};

    at.startScale = 1.0f;
    at.popScale = 1.25f;
    at.holdScale = 1.0f;

    at.hasBackgroundBar = true;
    at.barColor = {255, 255, 255, 150};
    at.textColor = {0, 0, 255, 255};

    animatedTextSystem.spawn(at);
}


void BattleScript::spawnBottomBarText(float screenW, float screenH, const std::string& text, float duration, SDL_Color textColor, SDL_Color barColor) {
    Tools::AnimatedText at;
    at.text = text;
    at.totalDuration = duration;
    at.popInDuration = 0.0f;
    at.holdDuration = duration > 0.5f ? duration - 0.5f : 0.0f;
    at.driftDuration = duration > 0.5f ? 0.5f : duration;

    at.startPos = {screenW * 0.5f, screenH * 0.85f};
    at.holdPos  = {screenW * 0.5f, screenH * 0.85f};
    at.endPos   = {screenW * 0.5f, screenH * 0.85f};

    at.startScale = 1.0f;
    at.popScale = 1.0f;
    at.holdScale = 1.0f;

    at.hasBackgroundBar = true;
    at.barColor = barColor;
    at.textColor = textColor;
    at.barWidth = screenW * 0.8f;
    at.barHeight = 60.0f;

    animatedTextSystem.spawn(at);
}

void BattleScript::onUpdate(float dt) {
    if (!(ctx && ctx->renderer && ctx->window)) return;

    int winW, winH;
    SDL_GetWindowSize(ctx->window, &winW, &winH);
    w = (float)winW;
    h = (float)winH;
    uiScale = UiScale(w, h);

    if (needRepopOptions) {
        needRepopOptions = false;
        playerDecisionTracksFinished = 0;
        shownOption1 = false;
        shownOption2 = false;
        showOptionTitle = false;
        optionsHidden = false;
        retractingOptions = false;
        retractStage = 0;
        // Fresh round: re-open both state machines. battleRevealComplete
        // MUST be cleared here, otherwise the reveal would refuse to
        // advance past stage 0 and the options would never appear again.
        battleRevealComplete  = false;
        battleRetractComplete = false;
        playerDecisionTracks.finished = false;
        playerDecisionTracks.wasFinished = false;
    }

    if (elapsed <= 0.0f) {
        if (!hasShownClashText) {
            hasShownClashText = true;
            spawnContenderClash(w, h);

            Particles::EmitterDef sparkDef;
            sparkDef.colorStart = {255, 220, 100, 255};
            sparkDef.colorEnd = {255, 100, 0, 0};
            sparkDef.speedMin = 80.0f;
            sparkDef.speedMax = 200.0f;
            sparkDef.lifetimeMin = 0.6f;
            sparkDef.lifetimeMax = 1.2f;
            sparkDef.sizeMin = 3.0f;
            sparkDef.sizeMax = 6.0f;
            sparkDef.endSize = 0.0f;
            sparkDef.gravity = 150.0f;

            particleBursts.spawnBurst(w * 0.5f, h * 0.5f, sparkDef, 60);
        }
    }

    if (animatedTextSystem.instances.size() == 0 && particleBursts.bursts.size() == 0 && hasShownClashText)
    {
        if (!shownOption1) {
            Entity attackCard = optionEntities[0];
            if (attackCard == (Entity)-1) {
                attackCard = ctx->scene->world.create_entity();
                ctx->scene->world.add_z_index(attackCard);
                ctx->scene->world.add_metadata(attackCard);
                ctx->scene->world.add_position(attackCard);
                ctx->scene->world.z_index_pool[attackCard].z = 0;
                ctx->scene->world.metadata_pool[attackCard].name = "AttackCard";
                ctx->scene->world.add_texture_ref(attackCard);
                ctx->scene->world.texture_ref_pool[attackCard].resourceName = "AttackCard";
                optionEntities[0] = attackCard;
            }
            ctx->scene->world.texture_ref_pool[attackCard].resourceName = "AttackCard";
            ctx->scene->world.position_pool[attackCard] = {(w * 0.5f) - 128.0f * uiScale, h + 128.0f * uiScale};

            ResetTrackFlags(playerDecisionTracks);
            playerDecisionTracks.target = attackCard;
            playerDecisionTracks.points = {
                {(w * 0.5f) - 128.0f * uiScale, h + 128.0f * uiScale},
                {(w * 0.5f) - 128.0f * uiScale, h * 0.5f}
            };
            playerDecisionTracks.durations = {1.0f};
            playerDecisionTracks.Play();
            shownOption1 = true;
        }

        if (attackStarted && !attackAnimTriggered && ctx->battleEncounter.approacherEntity != (Entity)-1) {
            attackAnimTriggered = true;

            ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].play("attack-pt-1", true, true);
            ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].active().loopLimit = 1;
            ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].active().onLoopCompleted = [this]() {
                ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].play("attack-pt-2", true, true);
                ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].active().loopLimit = 1;

                ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].active().onLoopCompleted = [this]()
                {
                    if (!PlayerArrowCreated &&
                        ctx->battleEncounter.approacherEntity != (Entity)-1 &&
                        ctx->battleEncounter.challengerEntity != (Entity)-1)
                    {
                        const float arrowUiScale = UiScale(w, h);
                        const float leftX  = kSideMargin * arrowUiScale;
                        const float barY   = h * kBarYFrac;
                        const float rightX = w - (kSideMargin * arrowUiScale) - (kBarWidth * arrowUiScale);
                        const float barY2  = h * 0.5f;

                        Entity arrow = ctx->scene->world.create_entity();
                        ctx->scene->world.add_z_index(arrow);
                        ctx->scene->world.add_metadata(arrow);
                        ctx->scene->world.add_position(arrow);
                        ctx->scene->world.add_rotation(arrow);
                        ctx->scene->world.z_index_pool[arrow].z = 0;
                        ctx->scene->world.metadata_pool[arrow].name = "Player_Arrow";
                        ctx->scene->world.position_pool[arrow] = {leftX + 120.0f * arrowUiScale, barY + 60.0f * arrowUiScale};
                        ctx->scene->world.add_animation_state(arrow);
                        std::string fp = "OpenWorld/resources/Player_Arrow.animres";
                        ProjectScript_Assign_AnimRes(ctx->scene->world, arrow, fp);
                        powerupEntities[1] = arrow;
                        ctx->scene->world.animation_state_pool[arrow].play("Player_Arrow");

                        ResetTrackFlags(playerAttackTracks);
                        playerAttackTracks.target = arrow;
                        playerAttackTracks.points = {
                            {ctx->scene->world.position_pool[arrow].x, ctx->scene->world.position_pool[arrow].y},
                            {ctx->scene->world.position_pool[arrow].x + 180.0f * arrowUiScale, ctx->scene->world.position_pool[arrow].y - 90.0f * arrowUiScale},
                            {ctx->scene->world.position_pool[arrow].x + 360.0f * arrowUiScale, ctx->scene->world.position_pool[arrow].y + 30.0f * arrowUiScale},
                            {rightX - 50.0f, barY2 + 110.0f * arrowUiScale}
                        };
                        playerAttackTracks.durations = {
                            0.5f,
                            0.5f,
                            1.0f
                        };
                        playerAttackTracks.useExplicitRotations = true;
                        playerAttackTracks.rotations = {
                            0,
                            25,
                            -10,
                            0
                        };
                        playerAttackTracks.Play();
                        PlayerArrowCreated = true;

                        ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].play("battle_idle");
                        attackStarted = false;
                        attackAnimTriggered = false;
                    }
                };
            };
        }

        if (enemyAttackStarted && !enemyAttackAnimTriggered && ctx->battleEncounter.challengerEntity != (Entity)-1) {
            enemyAttackAnimTriggered = true;
            ctx->scene->world.animation_state_pool[ctx->battleEncounter.challengerEntity].play("attack", true, true);
            ctx->scene->world.animation_state_pool[ctx->battleEncounter.challengerEntity].active().loopLimit = 1;

            ctx->scene->world.animation_state_pool[ctx->battleEncounter.challengerEntity].active().onLoopCompleted = [this]() {
                if (!bluePulseCreated) {
                    float pulseUiScale = UiScale(w, h);
                    float rightX = w - (kSideMargin * pulseUiScale) - (kBarWidth * pulseUiScale);
                    float barY2  = h * 0.5f;

                    Entity e = ctx->scene->world.create_entity();
                    ctx->scene->world.add_z_index(e);
                    ctx->scene->world.add_metadata(e);
                    ctx->scene->world.add_position(e);
                    ctx->scene->world.add_rotation(e);
                    ctx->scene->world.z_index_pool[e].z = 0;
                    ctx->scene->world.metadata_pool[e].name = "MathHorseMan_BluePulse";
                    ctx->scene->world.position_pool[e] = {rightX - 57.0f * pulseUiScale, barY2 + 87.0f * pulseUiScale};
                    ctx->scene->world.add_animation_state(e);
                    std::string fp = "OpenWorld/resources/MathHorseMen_BluePulse.animres";
                    ProjectScript_Assign_AnimRes(ctx->scene->world, e, fp);
                    powerupEntities[0] = e;
                    ctx->scene->world.animation_state_pool[e].play("MathHorseMen_BluePulse");
                    float leftX = kSideMargin * pulseUiScale;
                    float barY  = h * kBarYFrac;

                    ResetTrackFlags(enemyPowerupTracks);
                    enemyPowerupTracks.target = e;
                    enemyPowerupTracks.points = {
                        {ctx->scene->world.position_pool[e].x, ctx->scene->world.position_pool[e].y},
                        {ctx->scene->world.position_pool[e].x - 100.0f * pulseUiScale, ctx->scene->world.position_pool[e].y - 100.0f * pulseUiScale},
                        {ctx->scene->world.position_pool[e].x - 100.0f * pulseUiScale, ctx->scene->world.position_pool[e].y + 50.0f * pulseUiScale},
                        {leftX + 25.0f * pulseUiScale, barY + 100.0f * pulseUiScale}
                    };
                    enemyPowerupTracks.durations = {
                        0.5f,
                        0.5f,
                        1.0f
                    };
                    enemyPowerupTracks.useExplicitRotations = true;
                    enemyPowerupTracks.rotations = {
                        -45,
                        45,
                        0,
                        0
                    };
                    enemyPowerupTracks.Play();
                    bluePulseCreated = true;
                    ctx->scene->world.animation_state_pool[ctx->battleEncounter.challengerEntity].play("idle", true, true);
                    enemyAttackStarted = false;
                    enemyAttackAnimTriggered = false;
                }
            };
        }
    }


    if (battle_idle) {
        if (!battleIdleAnimStarted) {
            battleIdleAnimStarted = true;
            if (ctx->battleEncounter.approacherEntity != (Entity)-1 && ctx->battleEncounter.approacherEntity < ctx->scene->world.entity_count && ctx->scene->world.has_animation_state[ctx->battleEncounter.approacherEntity])
                ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].play("battle_idle");
            if (ctx->battleEncounter.challengerEntity != (Entity)-1 && ctx->battleEncounter.challengerEntity < ctx->scene->world.entity_count && ctx->scene->world.has_animation_state[ctx->battleEncounter.challengerEntity])
                ctx->scene->world.animation_state_pool[ctx->battleEncounter.challengerEntity].play("idle");
        }
    } else {
        battleIdleAnimStarted = false;
    }


    if (playerDecisionTracks.finished && !playerDecisionTracks.wasFinished)
    {
        playerDecisionTracks.wasFinished = true;

        if (retractingOptions) {
            // Retract state machine -- hard latched by battleRetractComplete
            // so it cannot restart itself even if finished/wasFinished slip.
            if (!battleRetractComplete) {
                retractStage++;
                switch (retractStage) {
                    case 1:
                        if (optionEntities[1] != (Entity)-1) {
                            ResetTrackFlags(playerDecisionTracks);
                            playerDecisionTracks.target = optionEntities[1];
                            playerDecisionTracks.points = {
                                {(w * 0.5f), h * 0.5f},
                                {(w * 0.5f), h + 128.0f * uiScale}
                            };
                            playerDecisionTracks.durations = {1.0f};
                            playerDecisionTracks.Play();
                        } else {
                            retractStage = 2;
                        }
                        break;
                    case 2:
                        if (optionEntities[0] != (Entity)-1) {
                            ResetTrackFlags(playerDecisionTracks);
                            playerDecisionTracks.target = optionEntities[0];
                            playerDecisionTracks.points = {
                                {(w * 0.5f) - 128.0f * uiScale, h * 0.5f},
                                {(w * 0.5f) - 128.0f * uiScale, h + 128.0f * uiScale}
                            };
                            playerDecisionTracks.durations = {1.0f};
                            playerDecisionTracks.Play();
                        } else {
                            retractStage = 3;
                        }
                        break;
                    case 3:
                    default:
                        battleRetractComplete = true;
                        retractingOptions = false;
                        optionsHidden = true;
                        if (mathDialog) {
                            mathDialog->open();
                            isMathDialogActive = true;
                        }
                        break;
                }
            }
        } else if (!battleRevealComplete) {
            // Reveal state machine -- same latch. Once battleRevealComplete
            // is true, no amount of finished/wasFinished churn can restart
            // the option fly-ins this round.
            playerDecisionTracksFinished++;
            switch(playerDecisionTracksFinished)
            {
                case 1:
                    if (!shownOption2) {
                        Entity shieldCard = optionEntities[1];
                        if (shieldCard == (Entity)-1) {
                            shieldCard = ctx->scene->world.create_entity();
                            ctx->scene->world.add_z_index(shieldCard);
                            ctx->scene->world.add_metadata(shieldCard);
                            ctx->scene->world.add_position(shieldCard);
                            ctx->scene->world.z_index_pool[shieldCard].z = 0;
                            ctx->scene->world.metadata_pool[shieldCard].name = "ShieldCard";
                            ctx->scene->world.add_texture_ref(shieldCard);
                            optionEntities[1] = shieldCard;
                        }
                        ctx->scene->world.texture_ref_pool[shieldCard].resourceName =
                            CardTextureName(CARD_SHIELD, false, CanDefend(leftHealthbar));
                        ctx->scene->world.position_pool[shieldCard] = {(w * 0.5f), h + 128.0f * uiScale};

                        ResetTrackFlags(playerDecisionTracks);
                        playerDecisionTracks.target = shieldCard;
                        playerDecisionTracks.points = {
                            {(w * 0.5f), h + 128.0f * uiScale},
                            {(w * 0.5f), h * 0.5f}
                        };
                        playerDecisionTracks.durations = {1.0f};
                        playerDecisionTracks.Play();
                        shownOption2 = true;
                    }
                    break;
                case 2:
                    if (!showOptionTitle) {
                        Entity optionTitleText = optionInfoEntities[0];
                        if (optionTitleText == (Entity)-1) {
                            optionTitleText = ctx->scene->world.create_entity();
                            ctx->scene->world.add_z_index(optionTitleText);
                            ctx->scene->world.add_metadata(optionTitleText);
                            ctx->scene->world.add_position(optionTitleText);
                            ctx->scene->world.z_index_pool[optionTitleText].z = 0;
                            ctx->scene->world.metadata_pool[optionTitleText].name = "OptionTitleText";
                            ctx->scene->world.add_animation_state(optionTitleText);
                            std::string fp = "OpenWorld/resources/combatOptions.animres";
                            ProjectScript_Assign_AnimRes(ctx->scene->world, optionTitleText, fp);
                            optionInfoEntities[0] = optionTitleText;
                        }
                        ctx->scene->world.position_pool[optionTitleText] = {(w * 0.5f) - 120.0f * uiScale, -128.0f * uiScale };

                        ResetTrackFlags(playerDecisionTracks);
                        playerDecisionTracks.target = optionTitleText;
                        playerDecisionTracks.points = {
                            {(w * 0.5f)  - 120.0f * uiScale, -128.0f * uiScale},
                            {(w * 0.5f)  - 120.0f * uiScale, (h * 0.5f) - 128.0f * uiScale}
                        };
                        playerDecisionTracks.durations = {1.0f};
                        playerDecisionTracks.Play();
                        ctx->scene->world.animation_state_pool[optionTitleText].play("default");
                        showOptionTitle = true;
                    }
                    break;
                case 3:
                default:
                    // Reveal is done for this round -- latch it shut.
                    battleRevealComplete = true;
                    break;
            }
        }
    }

    elapsed += dt;

    leftHealthbar.update(dt);
    rightHealthbar.update(dt);
    animatedTextSystem.update(dt);
    particleBursts.update(dt);
    enemyPowerupTracks.Update(dt);
    playerAttackTracks.Update(dt);
    playerDecisionTracks.Update(dt);
    for (auto& fx : cardFx) fx.update(dt);

    if (optionEntities[CARD_SHIELD] != (Entity)-1 && !CanDefend(leftHealthbar)) {
        cardFx[CARD_SHIELD].held = false;
    }

    if (!retractingOptions && !optionsHidden) {
        // Pin each piece to its resting spot (this is what keeps them anchored
        // through a window resize) -- but ONLY once its OWN fly-in has started
        // this round (shownOption1 / shownOption2 / showOptionTitle).
        //
        // Previously the entities from the last round were pinned the instant
        // needRepopOptions cleared optionsHidden, i.e. BEFORE the reveal had
        // reached them. From round 2 on, the shield card and the title would
        // snap to their final spots while the attack card was still flying in,
        // then get yanked off-screen and fly in AGAIN when their own turn in
        // the reveal came up -- which is the "options / title repeat their
        // cutscene" bug. Until a piece's turn comes it now just stays parked
        // off-screen where the retract left it.
        auto flying = [&](Entity e) {
            return playerDecisionTracks.target == e && !playerDecisionTracks.finished;
        };

        if (shownOption1 && optionEntities[0] != (Entity)-1 && !flying(optionEntities[0])) {
            ctx->scene->world.position_pool[optionEntities[0]] = {(w * 0.5f) - 128.0f * uiScale, h * 0.5f};
        }
        if (shownOption2 && optionEntities[1] != (Entity)-1 && !flying(optionEntities[1])) {
            ctx->scene->world.position_pool[optionEntities[1]] = {(w * 0.5f), h * 0.5f};
        }
        if (showOptionTitle && optionInfoEntities[0] != (Entity)-1 && !flying(optionInfoEntities[0])) {
            ctx->scene->world.position_pool[optionInfoEntities[0]] = {(w * 0.5f)  - 120.0f * uiScale, (h * 0.5f) - 128.0f * uiScale};
        }
    }

    // ---- Card hover / enabled-state sync ----------------------------------
    // Derived fresh every frame instead of only on mouse-motion events, so the
    // defend card flips between enabled / hovered / disabled the moment health
    // crosses 90 <-> 100 (or the reveal finishes) even if the cursor is sitting
    // perfectly still on it. It also clears any stale "Hovered" art left over
    // from before the options retracted.
    {
        float mx = 0.0f, my = 0.0f;
        SDL_GetMouseState(&mx, &my);
        hoveredCard = CardAtPoint(*ctx, mx, my, playerDecisionTracks.finished, leftHealthbar);

        auto& ecs = ctx->scene->world;
        for (int i = 0; i < CARD_COUNT; ++i) {
            const Entity e = optionEntities[i];
            if (e == (Entity)-1) continue;
            const bool enabled = (i != CARD_SHIELD) || CanDefend(leftHealthbar);
            const char* want = CardTextureName(i, hoveredCard == i, enabled);
            std::string& cur = ecs.texture_ref_pool[e].resourceName;
            if (cur != want) cur = want;
        }
    }

    if (playerAttackTracks.finished && !playerAttackTracks.wasFinished)
    {
        playerAttackTracks.wasFinished = true;
        if (!playerArrowHitResolved) {
            playerArrowHitResolved = true;
            playerAttackTracksFinished++;
            switch(playerAttackTracksFinished)
            {
                case 1:
                {
                    rightHealthbar.damage(10.0f);
                    rightHealthbar.triggerShake(5.0f, 0.5f);
                    Tools::ActivateQuickShock(ctx->gamepad);

                    const float scarUiScale = UiScale(w, h);
                    const float rightX = w - (kSideMargin * scarUiScale) - (kBarWidth * scarUiScale);
                    const float barY2  = h * 0.5f;

                    Entity scar = ctx->scene->world.create_entity();
                    ctx->scene->world.add_z_index(scar);
                    ctx->scene->world.add_metadata(scar);
                    ctx->scene->world.add_position(scar);
                    ctx->scene->world.z_index_pool[scar].z = 0;
                    ctx->scene->world.metadata_pool[scar].name = "battleScar";
                    ctx->scene->world.position_pool[scar] = {rightX - 25.0f * scarUiScale, barY2 + 100.0f * scarUiScale};
                    ctx->scene->world.add_texture_ref(scar);
                    ctx->scene->world.texture_ref_pool[scar].resourceName = "battleScar";
                    woundedEntities[1] = scar;

                    if (powerupEntities[1] != (Entity)-1) {
                        ctx->scene->world.animation_state_pool[powerupEntities[1]].play("Player_Arrow_FadeOut", true, false);
                    }

                    if (rightHealthbar.getPercentage() <= 0.0f) {
                        SDL_Log("Player wins");
                    }

                    needRepopOptions = true;
                    break;
                }
            }
        }
    }

    if (enemyPowerupTracks.finished && !enemyPowerupTracks.wasFinished)
    {
        enemyPowerupTracks.wasFinished = true;
        enemyPowerupTracksFinished++;
        switch(enemyPowerupTracksFinished)
        {
            case 1:
                auto& approacherAnim = ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity];

                approacherAnim.play("hurt", true, true);
                approacherAnim.active().loopLimit = 1;

                approacherAnim.active().onLoopCompleted = [this]() {
                    leftHealthbar.damage(10.0f);
                    leftHealthbar.triggerShake(5.0f, 0.5f);
                    Tools::ActivateQuickShock(ctx->gamepad);
                    Entity e = ctx->scene->world.create_entity();
                    ctx->scene->world.add_z_index(e);
                    ctx->scene->world.add_metadata(e);
                    ctx->scene->world.add_position(e);
                    ctx->scene->world.z_index_pool[e].z = 0;
                    ctx->scene->world.metadata_pool[e].name = "battleScar";
                    float scarUiScale = UiScale(w, h);
                    float leftX = kSideMargin * scarUiScale;
                    float barY  = h * kBarYFrac;
                    ctx->scene->world.position_pool[e] = {leftX + 25.0f * scarUiScale, barY + 100.0f * scarUiScale};
                    ctx->scene->world.add_texture_ref(e);
                    ctx->scene->world.texture_ref_pool[e].resourceName = "battleScar";
                    woundedEntities[0] = e;

                    if (leftHealthbar.getPercentage() <= 0.0f) {
                        SDL_Log("Player died");
                    }
                };

                // The approacher's hurt animation is what actually returns
                // to idle and re-arms the round. This callback can be
                // invoked on EVERY frame after the clip finishes -- without
                // the latch, needRepopOptions would flip true every frame,
                // the reveal would restart on every frame (options/title
                // slide in forever) and Tools::ActivateQuickShock on the
                // onLoopCompleted above would hammer the gamepad.
                approacherAnim.active().onAllLoopsCompleted = [this]() {
                    if (enemyAttackHitResolved) return;
                    enemyAttackHitResolved = true;

                    ctx->scene->world.animation_state_pool[ctx->battleEncounter.approacherEntity].play("battle_idle");
                    if (powerupEntities[0] != (Entity)-1) {
                        ctx->scene->world.animation_state_pool[powerupEntities[0]].play("MathHorseMen_BluePulse_FadeOut", true, false);
                    }
                    needRepopOptions = true;
                };

                break;
        }
    }
}

SDL_FRect CardRect(GameContext& ctx, Entity e, const char* baseTexture) {
    SDL_Texture* tex = ProjectScript_IMG_GetTexture(baseTexture);
    if (!tex) return {0, 0, 0, 0};
    float tw, th;
    SDL_GetTextureSize(tex, &tw, &th);
    float s = ctx.camera.zoom * Engine::ComputeAutoScale(ctx.renderer);
    const auto& p = ctx.scene->world.position_pool[e];
    return { p.x, p.y, tw * s, th * s };
}

void BattleScript::onEvent(const SDL_Event& e) {
    if (!ctx) return;

    if (isMathDialogActive && mathDialog) {
        mathDialog->handleEvent(e);
        return;
    }

    auto interactive = [&](int i) {
        return CardInteractive(i, playerDecisionTracks.finished, leftHealthbar);
    };

    auto cardAt = [&](float mx, float my) {
        return CardAtPoint(*ctx, mx, my, playerDecisionTracks.finished, leftHealthbar);
    };

    switch (e.type) {
        case SDL_EVENT_MOUSE_MOTION: {
            // Hover art (both cards) is applied every frame from onUpdate();
            // motion only has to keep the pressed card's grow in step.
            if (pressedCard != -1) {
                int hot = cardAt(e.motion.x, e.motion.y);
                if (interactive(pressedCard))
                    cardFx[pressedCard].held = (hot == pressedCard);
                else
                    cardFx[pressedCard].held = false;
            }
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_DOWN: {
            if (e.button.button != SDL_BUTTON_LEFT) break;
            int hit = cardAt(e.button.x, e.button.y);
            ProjectScript_MIXER_PlaySound("BtnPress", 2.0f, 1.0f);
            if (hit != -1) { pressedCard = hit; cardFx[hit].held = true; }
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_UP: {
            if (e.button.button != SDL_BUTTON_LEFT || pressedCard == -1) break;
            int card     = pressedCard;
            int released = cardAt(e.button.x, e.button.y);
            cardFx[card].held = false;
            pressedCard = -1;
            if (released == card) onCardActivated(card);
            break;
        }
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            if (pressedCard != -1) { cardFx[pressedCard].held = false; pressedCard = -1; }
            break;
        default: break;
    }
}

void BattleScript::onCardActivated(int card) {
    if (card != CARD_ATTACK && card != CARD_SHIELD) return;
    if (retractingOptions || isMathDialogActive || attackStarted || enemyAttackStarted) return;

    // Defend is only offered at <= 90 HP. Re-checked here as well as in
    // hit-testing so a stray call can never start a defend round at full health.
    if (card == CARD_SHIELD && !CanDefend(leftHealthbar)) return;

    // Both cards go through the SAME retract -> math question flow. The only
    // difference is what a correct answer does (see the dialog callback in
    // onStart): Attack fires the arrow, Defend heals. A wrong answer means the
    // enemy attacks as usual in either mode.
    pendingHeal = (card == CARD_SHIELD);

    battle_idle = false;
    battleIdleAnimStarted = false;

    retractingOptions = true;
    retractStage = 0;
    // New round of retraction -- clear the terminal latch so the
    // state machine can advance through its three stages again.
    battleRetractComplete = false;
    if (optionInfoEntities[0] != (Entity)-1) {
        ResetTrackFlags(playerDecisionTracks);
        playerDecisionTracks.target = optionInfoEntities[0];
        playerDecisionTracks.points = {
            {(w * 0.5f) - 120.0f * uiScale, (h * 0.5f) - 128.0f * uiScale},
            {(w * 0.5f) - 120.0f * uiScale, -128.0f * uiScale}
        };
        playerDecisionTracks.durations = {1.0f};
        playerDecisionTracks.Play();
    }
}

void BattleScript::onDraw() {
    if (!(ctx && ctx->renderer && ctx->window)) return;

    int winW, winH;
    SDL_GetWindowSize(ctx->window, &winW, &winH);
    w = (float)winW;
    h = (float)winH;

    SDL_SetRenderDrawColor(ctx->renderer, 30, 20, 40, 255);
    SDL_FRect backdrop = {0.0f, 0.0f, w, h};
    SDL_RenderFillRect(ctx->renderer, &backdrop);

    if (backdropBiomeTexture.find("grass") != std::string::npos)
    {
        SDL_Texture* backdropTex = ProjectScript_IMG_GetTexture("battleBackgroundGrass");
        if (backdropTex) {
            SDL_FRect dest = {0.0f, 0.0f, w, h};
            SDL_RenderTexture(ctx->renderer, backdropTex, nullptr, &dest);
        }
    }

    uiScale = UiScale(w, h);
    float barY   = h * kBarYFrac;
    float barY2 = h * 0.5f;
    float leftX  = kSideMargin * uiScale;
    float rightX = w - (kSideMargin * uiScale) - (kBarWidth * uiScale);

    leftHealthbar.render(ctx->renderer, leftX, barY);
    rightHealthbar.render(ctx->renderer, rightX, barY2);

    auto& world = ctx->scene->world;
    Entity approacher = ctx->battleEncounter.approacherEntity;
    Entity challenger = ctx->battleEncounter.challengerEntity;

    if (approacher != (Entity)-1 && approacher < world.entity_count && world.has_animation_state[approacher])
    {
        Components::Position screenPos = {leftX, barY + 50.0f * uiScale};
        render_entity_animation(ctx->renderer, world, approacher, screenPos.x, screenPos.y, ctx->camera.zoom);
    }

    if (challenger != (Entity)-1 && challenger < world.entity_count && world.has_animation_state[challenger])
    {
        Components::Position screenPos = {rightX, barY2 + 50.0f * uiScale};
        render_entity_animation(ctx->renderer, world, challenger, screenPos.x, screenPos.y, ctx->camera.zoom);
    }

    for (Entity e : powerupEntities)
    {
        if (e != (Entity)-1)
            render_entity_animation(ctx->renderer, world, e, world.position_pool[e].x, world.position_pool[e].y, ctx->camera.zoom);
    }

    for (Entity e : woundedEntities)
    {
        if (e != (Entity)-1)
            render_entity_texture(ctx->renderer, world, e, world.position_pool[e].x, world.position_pool[e].y, ctx->camera.zoom);
    }

    for (size_t i = 0; i < optionEntities.size(); ++i) {
        Entity e = optionEntities[i];
        if (e == (Entity)-1) continue;

        SDL_FRect r = CardRect(*ctx, e, world.texture_ref_pool[e].resourceName.c_str());
        float k = cardFx[i].scale();

        render_entity_texture(ctx->renderer, world, e,
                              r.x - r.w * (k - 1.0f) * 0.5f,
                              r.y - r.h * (k - 1.0f) * 0.5f,
                              ctx->camera.zoom * k);
    }

    for (Entity e : optionInfoEntities)
    {
        if (e != (Entity)-1)
            render_entity_animation(ctx->renderer, world, e, world.position_pool[e].x, world.position_pool[e].y, ctx->camera.zoom);
    }


    TTF_Font* font = ProjectScript_TTF_GetFont("gameFont");
    if (font && ctx->textEngine) {
        auto drawLabel = [&](const std::string& text, float x, float y) {
            SDL_Color color = {235, 235, 245, 255};
            SDL_Surface* surf = TTF_RenderText_Blended(font, text.c_str(), text.size(), color);
            if (!surf) return;
            SDL_Texture* tex = SDL_CreateTextureFromSurface(ctx->renderer, surf);
            if (tex) {
                SDL_FRect dst = { x, y, surf->w * uiScale, surf->h * uiScale };
                SDL_RenderTexture(ctx->renderer, tex, nullptr, &dst);
                SDL_DestroyTexture(tex);
            }
            SDL_DestroySurface(surf);
        };
        drawLabel(leftName,  leftX,  barY - kNameGap * uiScale);
        drawLabel(rightName, rightX, barY2 - kNameGap * uiScale);
    }

    particleBursts.render(ctx->renderer, ctx->camera, true);
    animatedTextSystem.render(ctx->renderer, ctx->textEngine, font);

    if (mathDialog && isMathDialogActive) {
        mathDialog->render();
    }
}

void BattleScript::onEnd() {
    SDL_Log("[BattleScript] onEnd");
}


void BattleScript::showAttackResultText(const std::string& text) {
    if (!ctx || !ctx->window) return;
    int winW, winH;
    SDL_GetWindowSize(ctx->window, &winW, &winH);
    spawnBottomBarText((float)winW, (float)winH, text, 2.5f, {255,255,255,255}, {0,0,0,180});
}