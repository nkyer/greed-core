#include "core.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TABU_SLOTS 2048
#define TABU_LIMIT 1536
#define LOG_LINES 128
#define LOG_LEN 192

typedef struct {
    const CoreWindow *items[CORE_MAX_WINDOWS];
    size_t count;
} View;

typedef struct {
    int used;
    char name[CORE_ID_LEN];
    int have_last;
    uint64_t last_signature;
    int stable;
    int have_pause;
    uint64_t pause_signature;
    double pause_until;
} WorkspaceState;

typedef struct {
    int used;
    uint64_t key;
    double until;
} TabuSlot;

typedef enum {
    PENDING_NONE = 0,
    PENDING_LOCAL,
    PENDING_REINSERT
} PendingKind;

typedef struct {
    PendingKind kind;
    char workspace[CORE_ID_LEN];
    char window[CORE_ID_LEN];
    char target[CORE_ID_LEN];
    char active[CORE_ID_LEN];
    CoreDirection direction;
    double ratio;
    double before_score;
    double started;
    uint64_t key;
    int retries;
    size_t before_count;
    char before_ids[CORE_MAX_WINDOWS][CORE_ID_LEN];
} Pending;

typedef struct {
    int found;
    double ratio;
    const CoreWindow *window;
    CoreDirection direction;
} LocalMove;

typedef struct {
    int found;
    double penalty;
    const CoreWindow *window;
    const CoreWindow *target;
    uint64_t key;
} ReinsertMove;

struct Core {
    CoreConfig config;
    int enabled;
    int was_disabled;
    int reinsert_enabled;
    int reinsert_failures;
    WorkspaceState workspaces[CORE_MAX_WORKSPACES];
    size_t next_workspace;
    TabuSlot tabu[TABU_SLOTS];
    size_t tabu_count;
    Pending pending;
    char logs[LOG_LINES][LOG_LEN];
    size_t log_head;
    size_t log_size;
    CoreLogFn logger;
    void *logger_data;
    unsigned long local_moves;
    unsigned long reinserts;
    unsigned long blocked;
    size_t last_windows;
    size_t last_workspaces;
    double last_ratio;
};

static const char *const direction_names[CORE_DIRECTION_COUNT] = {"left", "right", "up", "down"};

const char *core_direction_name(CoreDirection direction)
{
    if ((int)direction < 0 || direction >= CORE_DIRECTION_COUNT)
        return "";
    return direction_names[direction];
}

const char *core_version(void)
{
    return CORE_VERSION;
}

void core_config_default(CoreConfig *config)
{
    config->poll_interval = 0.02;
    config->disabled_poll_interval = 0.25;
    config->settle_interval = 0.015;
    config->settle_max = 0.6;
    config->stable_count = 2;
    config->max_ratio = 2.4;
    config->neighbor_ratio = 3.5;
    config->tolerance = 16.0;
    config->tabu_ttl = 8.0;
    config->pause_ttl = 2.5;
    config->min_gain = 0.05;
    config->min_help = 0.02;
    config->candidate_count = 12;
    config->max_reinsert_failures = 3;
    config->max_reinsert_retries = 2;
}

static uint64_t mix(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static uint64_t combine(uint64_t seed, uint64_t value)
{
    return mix(seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2)));
}

static uint64_t hash_string(const char *text)
{
    uint64_t hash = 1469598103934665603ULL;
    while (*text) {
        hash ^= (unsigned char)*text++;
        hash *= 1099511628211ULL;
    }
    return hash;
}

static uint64_t quantize(double value)
{
    return (uint64_t)(int64_t)llround(value);
}

static void copy_id(char *destination, const char *source)
{
    snprintf(destination, CORE_ID_LEN, "%s", source ? source : "");
}

static void log_line(Core *core, const char *format, ...)
{
    size_t slot;
    va_list args;
    if (core->log_size == LOG_LINES) {
        slot = core->log_head;
        core->log_head = (core->log_head + 1) % LOG_LINES;
    } else {
        slot = (core->log_head + core->log_size) % LOG_LINES;
        core->log_size++;
    }
    va_start(args, format);
    vsnprintf(core->logs[slot], LOG_LEN, format, args);
    va_end(args);
    if (core->logger)
        core->logger(core->logger_data, core->logs[slot]);
}

static double area_of(const CoreWindow *window)
{
    double area = window->w * window->h;
    return area < 1.0 ? 1.0 : area;
}

static int bucket_of(double value)
{
    return (int)lround(log(value) * 8.0);
}

static int eligible(const CoreWindow *window)
{
    return window->visible && !window->floating && !window->minimized
        && !window->fullscreen && !window->scratchpad;
}

static void build_view(const CoreSnapshot *snapshot, const char *workspace, View *view)
{
    size_t i;
    view->count = 0;
    if (!snapshot || !snapshot->windows)
        return;
    for (i = 0; i < snapshot->count && view->count < CORE_MAX_WINDOWS; i++) {
        const CoreWindow *window = &snapshot->windows[i];
        if (eligible(window) && strcmp(window->workspace, workspace) == 0)
            view->items[view->count++] = window;
    }
}

static int first_of_workspace(const CoreSnapshot *snapshot, size_t index)
{
    size_t i;
    const CoreWindow *window = &snapshot->windows[index];
    for (i = 0; i < index; i++) {
        const CoreWindow *other = &snapshot->windows[i];
        if (eligible(other) && strcmp(other->workspace, window->workspace) == 0)
            return 0;
    }
    return 1;
}

static uint64_t geometry_hash(const View *view)
{
    size_t i;
    uint64_t sum = 0;
    for (i = 0; i < view->count; i++) {
        const CoreWindow *window = view->items[i];
        uint64_t hash = hash_string(window->id);
        hash = combine(hash, quantize(window->x));
        hash = combine(hash, quantize(window->y));
        hash = combine(hash, quantize(window->w));
        hash = combine(hash, quantize(window->h));
        sum += hash;
    }
    return combine(sum, view->count);
}

static uint64_t area_signature(const View *view)
{
    size_t i;
    uint64_t sum = 0;
    for (i = 0; i < view->count; i++)
        sum += mix((uint64_t)(int64_t)bucket_of(area_of(view->items[i])) + 0x5bd1e995ULL);
    return combine(sum, view->count);
}

static double size_ratio(const View *view)
{
    size_t i;
    double low, high;
    if (view->count == 0)
        return 1.0;
    low = high = area_of(view->items[0]);
    for (i = 1; i < view->count; i++) {
        double area = area_of(view->items[i]);
        if (area < low)
            low = area;
        if (area > high)
            high = area;
    }
    return high / low;
}

static double penalty_of(const double *areas, size_t count)
{
    size_t i;
    double mean = 0.0, total = 0.0;
    if (count == 0)
        return 0.0;
    for (i = 0; i < count; i++)
        mean += log(areas[i]);
    mean /= (double)count;
    for (i = 0; i < count; i++) {
        double delta = log(areas[i]) - mean;
        total += delta * delta;
    }
    return total;
}

static double score_of(const View *view)
{
    size_t i;
    double areas[CORE_MAX_WINDOWS];
    for (i = 0; i < view->count; i++)
        areas[i] = area_of(view->items[i]);
    return penalty_of(areas, view->count);
}

static double overlap_of(double a0, double a1, double b0, double b1)
{
    return fmin(a1, b1) - fmax(a0, b0);
}

static int is_adjacent(const CoreWindow *window, CoreDirection direction, const CoreWindow *other, double tolerance)
{
    switch (direction) {
    case CORE_DIRECTION_RIGHT:
        return fabs(other->x - (window->x + window->w)) <= tolerance
            && overlap_of(window->y, window->y + window->h, other->y, other->y + other->h) > tolerance;
    case CORE_DIRECTION_LEFT:
        return fabs((other->x + other->w) - window->x) <= tolerance
            && overlap_of(window->y, window->y + window->h, other->y, other->y + other->h) > tolerance;
    case CORE_DIRECTION_DOWN:
        return fabs(other->y - (window->y + window->h)) <= tolerance
            && overlap_of(window->x, window->x + window->w, other->x, other->x + other->w) > tolerance;
    default:
        return fabs((other->y + other->h) - window->y) <= tolerance
            && overlap_of(window->x, window->x + window->w, other->x, other->x + other->w) > tolerance;
    }
}

static const CoreWindow *sibling_of(const View *view, const CoreWindow *window, double tolerance)
{
    size_t i;
    for (i = 0; i < view->count; i++) {
        const CoreWindow *other = view->items[i];
        if (other == window || strcmp(other->id, window->id) == 0)
            continue;
        if (fabs(other->x - window->x) <= tolerance && fabs(other->w - window->w) <= tolerance
            && (fabs(other->y - (window->y + window->h)) <= tolerance
                || fabs(window->y - (other->y + other->h)) <= tolerance))
            return other;
        if (fabs(other->y - window->y) <= tolerance && fabs(other->h - window->h) <= tolerance
            && (fabs(other->x - (window->x + window->w)) <= tolerance
                || fabs(window->x - (other->x + other->w)) <= tolerance))
            return other;
    }
    return NULL;
}

static TabuSlot *tabu_find(Core *core, uint64_t key, int create)
{
    size_t n;
    size_t start = (size_t)(key % TABU_SLOTS);
    for (n = 0; n < TABU_SLOTS; n++) {
        TabuSlot *slot = &core->tabu[(start + n) % TABU_SLOTS];
        if (slot->used) {
            if (slot->key == key)
                return slot;
            continue;
        }
        if (!create)
            return NULL;
        slot->used = 1;
        slot->key = key;
        slot->until = 0.0;
        core->tabu_count++;
        return slot;
    }
    return NULL;
}

static void tabu_clear(Core *core)
{
    memset(core->tabu, 0, sizeof(core->tabu));
    core->tabu_count = 0;
}

static int tabu_active(Core *core, uint64_t key, double now)
{
    TabuSlot *slot = tabu_find(core, key, 0);
    return slot && slot->until > now;
}

static void tabu_set(Core *core, uint64_t key, double until)
{
    TabuSlot *slot;
    if (core->tabu_count >= TABU_LIMIT)
        tabu_clear(core);
    slot = tabu_find(core, key, 1);
    if (slot)
        slot->until = until;
}

static uint64_t local_key(uint64_t signature, int bucket, CoreDirection direction)
{
    uint64_t key = combine(1, signature);
    key = combine(key, (uint64_t)(int64_t)bucket);
    return combine(key, (uint64_t)direction);
}

static uint64_t reinsert_key(uint64_t signature, int window_bucket, int target_bucket)
{
    uint64_t key = combine(2, signature);
    key = combine(key, (uint64_t)(int64_t)window_bucket);
    return combine(key, (uint64_t)(int64_t)target_bucket);
}

static int better_local(const LocalMove *best, double ratio, const CoreWindow *window, CoreDirection direction)
{
    int order;
    if (!best->found)
        return 1;
    if (ratio != best->ratio)
        return ratio > best->ratio;
    order = strcmp(window->id, best->window->id);
    if (order != 0)
        return order > 0;
    return strcmp(direction_names[direction], direction_names[best->direction]) > 0;
}

static void choose_local(Core *core, const View *view, double now, LocalMove *best)
{
    size_t i, j;
    int d;
    uint64_t signature = area_signature(view);
    best->found = 0;
    for (i = 0; i < view->count; i++) {
        const CoreWindow *window = view->items[i];
        for (d = 0; d < CORE_DIRECTION_COUNT; d++) {
            for (j = 0; j < view->count; j++) {
                const CoreWindow *other = view->items[j];
                double ratio;
                if (other == window || strcmp(other->id, window->id) == 0)
                    continue;
                if (!is_adjacent(window, (CoreDirection)d, other, core->config.tolerance))
                    continue;
                ratio = area_of(other) / area_of(window);
                if (ratio < core->config.neighbor_ratio)
                    continue;
                if (tabu_active(core, local_key(signature, bucket_of(area_of(window)), (CoreDirection)d), now))
                    continue;
                if (better_local(best, ratio, window, (CoreDirection)d)) {
                    best->found = 1;
                    best->ratio = ratio;
                    best->window = window;
                    best->direction = (CoreDirection)d;
                }
            }
        }
    }
}

static void sort_by_area(const View *view, const CoreWindow **sorted)
{
    size_t i, j;
    for (i = 0; i < view->count; i++) {
        const CoreWindow *current = view->items[i];
        double area = area_of(current);
        j = i;
        while (j > 0 && area_of(sorted[j - 1]) > area) {
            sorted[j] = sorted[j - 1];
            j--;
        }
        sorted[j] = current;
    }
}

static void choose_reinsert(Core *core, const View *view, double now, ReinsertMove *best)
{
    size_t i, j, k, low_end, high_start;
    const CoreWindow *sorted[CORE_MAX_WINDOWS];
    double current = score_of(view);
    uint64_t signature = area_signature(view);
    size_t limit = core->config.candidate_count > 0 ? (size_t)core->config.candidate_count : 1;
    best->found = 0;
    sort_by_area(view, sorted);
    low_end = view->count < limit ? view->count : limit;
    high_start = view->count > limit ? view->count - limit : 0;
    for (i = 0; i < low_end; i++) {
        const CoreWindow *window = sorted[i];
        const CoreWindow *sibling = sibling_of(view, window, core->config.tolerance);
        if (!sibling)
            continue;
        for (j = high_start; j < view->count; j++) {
            const CoreWindow *target = sorted[j];
            double areas[CORE_MAX_WINDOWS + 1];
            size_t count = 0;
            double penalty;
            uint64_t key;
            if (target == window || target == sibling)
                continue;
            key = reinsert_key(signature, bucket_of(area_of(window)), bucket_of(area_of(target)));
            if (tabu_active(core, key, now))
                continue;
            for (k = 0; k < view->count; k++) {
                const CoreWindow *other = view->items[k];
                double area;
                if (other == window)
                    continue;
                area = area_of(other);
                if (other == sibling)
                    area += area_of(window);
                if (other == target) {
                    areas[count++] = area / 2.0;
                    areas[count++] = area / 2.0;
                } else {
                    areas[count++] = area;
                }
            }
            penalty = penalty_of(areas, count);
            if (penalty < current - core->config.min_gain && (!best->found || penalty < best->penalty)) {
                best->found = 1;
                best->penalty = penalty;
                best->window = window;
                best->target = target;
                best->key = key;
            }
        }
    }
}

static WorkspaceState *workspace_state(Core *core, const char *name)
{
    size_t i;
    WorkspaceState *state;
    for (i = 0; i < CORE_MAX_WORKSPACES; i++)
        if (core->workspaces[i].used && strcmp(core->workspaces[i].name, name) == 0)
            return &core->workspaces[i];
    for (i = 0; i < CORE_MAX_WORKSPACES; i++)
        if (!core->workspaces[i].used)
            break;
    if (i == CORE_MAX_WORKSPACES) {
        i = core->next_workspace;
        core->next_workspace = (core->next_workspace + 1) % CORE_MAX_WORKSPACES;
    }
    state = &core->workspaces[i];
    memset(state, 0, sizeof(*state));
    state->used = 1;
    copy_id(state->name, name);
    return state;
}

static void workspaces_reset(Core *core)
{
    memset(core->workspaces, 0, sizeof(core->workspaces));
    core->next_workspace = 0;
}

static void plan_reset(CorePlan *plan)
{
    plan->count = 0;
    plan->workspace[0] = '\0';
}

static void plan_add(CorePlan *plan, CoreActionType type, const char *window, CoreDirection direction)
{
    CoreAction *action;
    if (plan->count >= CORE_MAX_ACTIONS)
        return;
    action = &plan->items[plan->count++];
    action->type = type;
    copy_id(action->window, window);
    action->direction = direction;
}

static void pending_begin(Core *core, PendingKind kind, const View *view, const char *workspace,
                          const char *window, const char *target, const char *active, double now)
{
    size_t i;
    Pending *pending = &core->pending;
    pending->kind = kind;
    copy_id(pending->workspace, workspace);
    copy_id(pending->window, window);
    copy_id(pending->target, target);
    copy_id(pending->active, active);
    pending->direction = CORE_DIRECTION_LEFT;
    pending->ratio = 0.0;
    pending->key = 0;
    pending->retries = 0;
    pending->started = now;
    pending->before_score = score_of(view);
    pending->before_count = view->count;
    for (i = 0; i < view->count; i++)
        copy_id(pending->before_ids[i], view->items[i]->id);
}

static int view_contains(const View *view, const char *id)
{
    size_t i;
    for (i = 0; i < view->count; i++)
        if (strcmp(view->items[i]->id, id) == 0)
            return 1;
    return 0;
}

static int same_window_set(const Pending *pending, const View *view)
{
    size_t i, j;
    if (pending->before_count != view->count)
        return 0;
    for (i = 0; i < view->count; i++) {
        int found = 0;
        for (j = 0; j < pending->before_count; j++) {
            if (strcmp(pending->before_ids[j], view->items[i]->id) == 0) {
                found = 1;
                break;
            }
        }
        if (!found)
            return 0;
    }
    return 1;
}

static void update_stats(Core *core, const CoreSnapshot *snapshot)
{
    size_t i;
    View view;
    core->last_windows = 0;
    core->last_workspaces = 0;
    core->last_ratio = 1.0;
    for (i = 0; i < snapshot->count; i++) {
        double ratio;
        if (!eligible(&snapshot->windows[i]) || !first_of_workspace(snapshot, i))
            continue;
        build_view(snapshot, snapshot->windows[i].workspace, &view);
        core->last_workspaces++;
        core->last_windows += view.count;
        ratio = size_ratio(&view);
        if (ratio > core->last_ratio)
            core->last_ratio = ratio;
    }
}

Core *core_create(const CoreConfig *config)
{
    Core *core = calloc(1, sizeof(*core));
    if (!core)
        return NULL;
    if (config)
        core->config = *config;
    else
        core_config_default(&core->config);
    core->enabled = 1;
    core->reinsert_enabled = 1;
    core->last_ratio = 1.0;
    return core;
}

void core_destroy(Core *core)
{
    free(core);
}

void core_enable(Core *core)
{
    core->enabled = 1;
}

void core_disable(Core *core)
{
    core->enabled = 0;
    core->pending.kind = PENDING_NONE;
}

int core_toggle(Core *core)
{
    if (core->enabled)
        core_disable(core);
    else
        core_enable(core);
    return core->enabled;
}

int core_is_enabled(const Core *core)
{
    return core->enabled;
}

void core_get_status(const Core *core, CoreStatus *status)
{
    size_t i;
    size_t known = 0;
    for (i = 0; i < CORE_MAX_WORKSPACES; i++)
        if (core->workspaces[i].used)
            known++;
    status->version = CORE_VERSION;
    status->enabled = core->enabled;
    status->pending = core->pending.kind != PENDING_NONE;
    status->reinsert_enabled = core->reinsert_enabled;
    status->reinsert_failures = core->reinsert_failures;
    status->workspaces = core->last_workspaces ? core->last_workspaces : known;
    status->windows = core->last_windows;
    status->worst_ratio = core->last_ratio;
    status->local_moves = core->local_moves;
    status->reinserts = core->reinserts;
    status->blocked = core->blocked;
    status->tabu_entries = core->tabu_count;
    status->log_lines = core->log_size;
}

void core_set_logger(Core *core, CoreLogFn fn, void *userdata)
{
    core->logger = fn;
    core->logger_data = userdata;
}

size_t core_log_count(const Core *core)
{
    return core->log_size;
}

const char *core_log_line(const Core *core, size_t index)
{
    if (index >= core->log_size)
        return NULL;
    return core->logs[(core->log_head + index) % LOG_LINES];
}

size_t core_get_logs(const Core *core, char *buffer, size_t size)
{
    size_t i, used = 0;
    if (!buffer || size == 0)
        return 0;
    buffer[0] = '\0';
    for (i = 0; i < core->log_size; i++) {
        const char *line = core_log_line(core, i);
        size_t length = strlen(line);
        if (used + length + 2 > size)
            break;
        memcpy(buffer + used, line, length);
        used += length;
        buffer[used++] = '\n';
        buffer[used] = '\0';
    }
    return used;
}

void core_clear_logs(Core *core)
{
    core->log_head = 0;
    core->log_size = 0;
}

int core_fix(Core *core)
{
    size_t i;
    int repaired = 0;
    int tracked = 0;
    if (core->pending.kind != PENDING_NONE) {
        core->pending.kind = PENDING_NONE;
        repaired++;
    }
    if (!core->reinsert_enabled || core->reinsert_failures) {
        core->reinsert_enabled = 1;
        core->reinsert_failures = 0;
        repaired++;
    }
    if (core->tabu_count) {
        tabu_clear(core);
        repaired++;
    }
    for (i = 0; i < CORE_MAX_WORKSPACES; i++)
        if (core->workspaces[i].used)
            tracked = 1;
    if (tracked) {
        workspaces_reset(core);
        repaired++;
    }
    if (repaired)
        log_line(core, "fix: %d item(s) repaired", repaired);
    else
        log_line(core, "fix: nothing to repair");
    return repaired;
}

double core_poll_interval(const Core *core)
{
    return core->enabled ? core->config.poll_interval : core->config.disabled_poll_interval;
}

double core_settle_interval(const Core *core)
{
    return core->config.settle_interval;
}

int core_tick(Core *core, const CoreSnapshot *snapshot, double now, CorePlan *plan)
{
    size_t i;
    View view;
    char active[CORE_ID_LEN] = "";
    const CoreConfig *config = &core->config;
    plan_reset(plan);
    if (!core->enabled) {
        if (!core->was_disabled) {
            log_line(core, "disabled");
            core->was_disabled = 1;
        }
        workspaces_reset(core);
        core->pending.kind = PENDING_NONE;
        return 0;
    }
    if (core->was_disabled) {
        log_line(core, "enabled");
        core->was_disabled = 0;
    }
    if (!snapshot || (!snapshot->windows && snapshot->count))
        return 0;
    if (core->pending.kind != PENDING_NONE)
        return 0;
    update_stats(core, snapshot);
    for (i = 0; i < snapshot->count; i++)
        if (snapshot->windows[i].active)
            copy_id(active, snapshot->windows[i].id);
    for (i = 0; i < snapshot->count; i++) {
        const CoreWindow *first = &snapshot->windows[i];
        WorkspaceState *state;
        uint64_t signature;
        double ratio;
        int stable, paused;
        LocalMove local = {0};
        ReinsertMove reinsert = {0};
        if (!eligible(first) || !first_of_workspace(snapshot, i))
            continue;
        build_view(snapshot, first->workspace, &view);
        if (view.count < 3)
            continue;
        state = workspace_state(core, first->workspace);
        signature = geometry_hash(&view);
        stable = (state->have_last && state->last_signature == signature) ? state->stable + 1 : 0;
        state->have_last = 1;
        state->last_signature = signature;
        state->stable = stable;
        ratio = size_ratio(&view);
        if (ratio <= config->max_ratio) {
            state->have_pause = 0;
            continue;
        }
        paused = state->have_pause && state->pause_signature == signature;
        if (paused && now < state->pause_until)
            continue;
        if (stable < config->stable_count)
            continue;
        choose_local(core, &view, now, &local);
        if (local.found) {
            pending_begin(core, PENDING_LOCAL, &view, first->workspace, local.window->id, "", active, now);
            core->pending.direction = local.direction;
            core->pending.ratio = local.ratio;
            core->pending.key = local_key(area_signature(&view), bucket_of(area_of(local.window)), local.direction);
            copy_id(plan->workspace, first->workspace);
            plan_add(plan, CORE_ACTION_FOCUS, local.window->id, local.direction);
            plan_add(plan, CORE_ACTION_MOVE, local.window->id, local.direction);
            if (active[0] && strcmp(active, local.window->id) != 0)
                plan_add(plan, CORE_ACTION_FOCUS, active, local.direction);
            return 1;
        }

        if (core->reinsert_enabled)
            choose_reinsert(core, &view, now, &reinsert);
        if (!reinsert.found) {
            if (!paused)
                log_line(core, "%s: no moves, retry in %.1fs (ratio %.2f)", first->workspace, config->pause_ttl, ratio);
            state->have_pause = 1;
            state->pause_signature = signature;
            state->pause_until = now + config->pause_ttl;
            continue;
        }
        pending_begin(core, PENDING_REINSERT, &view, first->workspace, reinsert.window->id, reinsert.target->id, active, now);
        core->pending.key = reinsert.key;
        copy_id(plan->workspace, first->workspace);
        plan_add(plan, CORE_ACTION_TOGGLE_FLOATING, reinsert.window->id, CORE_DIRECTION_LEFT);
        plan_add(plan, CORE_ACTION_FOCUS, reinsert.target->id, CORE_DIRECTION_LEFT);
        plan_add(plan, CORE_ACTION_TOGGLE_FLOATING, reinsert.window->id, CORE_DIRECTION_LEFT);
        return 1;
    }
    return 0;
}

CoreCommitResult core_commit(Core *core, const CoreSnapshot *snapshot, double now, CorePlan *followup)
{
    View view;
    Pending *pending = &core->pending;
    WorkspaceState *state;
    int same, helped;
    plan_reset(followup);
    (void)now;
    if (pending->kind == PENDING_NONE)
        return CORE_COMMIT_IDLE;
    state = workspace_state(core, pending->workspace);
    state->have_last = 0;
    build_view(snapshot, pending->workspace, &view);
    if (view.count == 0) {
        pending->kind = PENDING_NONE;
        return CORE_COMMIT_DONE;
    }
    if (pending->kind == PENDING_REINSERT) {
        if (!view_contains(&view, pending->window) && pending->retries < core->config.max_reinsert_retries) {
            pending->retries++;
            copy_id(followup->workspace, pending->workspace);
            plan_add(followup, CORE_ACTION_TOGGLE_FLOATING, pending->window, CORE_DIRECTION_LEFT);
            return CORE_COMMIT_RETRY;
        }
        if (pending->active[0] && view_contains(&view, pending->active)) {
            copy_id(followup->workspace, pending->workspace);
            plan_add(followup, CORE_ACTION_FOCUS, pending->active, CORE_DIRECTION_LEFT);
        }
    }
    same = same_window_set(pending, &view);
    helped = !(score_of(&view) >= pending->before_score - core->config.min_help);
    if (pending->kind == PENDING_LOCAL) {
        if (same && !helped) {
            tabu_set(core, pending->key, pending->started + core->config.tabu_ttl);
            core->blocked++;
            log_line(core, "%s: %.6s -> %s did not help, blocked", pending->workspace, pending->window,
                     core_direction_name(pending->direction));
        } else {
            core->local_moves++;
            log_line(core, "%s: %zu windows, %.6s -> %s (neighbor x%.1f), ratio %.2f", pending->workspace,
                     view.count, pending->window, core_direction_name(pending->direction), pending->ratio,
                     size_ratio(&view));
        }
    } else if (same) {
        if (!helped) {
            tabu_set(core, pending->key, pending->started + core->config.tabu_ttl);
            core->blocked++;
            core->reinsert_failures++;
            log_line(core, "%s: reinsert %.6s -> %.6s did not help (%d/%d)", pending->workspace, pending->window,
                     pending->target, core->reinsert_failures, core->config.max_reinsert_failures);
            if (core->reinsert_failures >= core->config.max_reinsert_failures) {
                core->reinsert_enabled = 0;
                log_line(core, "reinsert disabled: window returns to the wrong tile");
            }
        } else {
            core->reinsert_failures = 0;
            core->reinserts++;
            log_line(core, "%s: %zu windows, reinserted %.6s -> %.6s, ratio %.2f", pending->workspace, view.count,
                     pending->window, pending->target, size_ratio(&view));
        }
    }
    pending->kind = PENDING_NONE;
    return CORE_COMMIT_DONE;
}

void core_settle_begin(const Core *core, CoreSettle *settle, double now)
{
    settle->previous = 0;
    settle->have_previous = 0;
    settle->same = 0;
    settle->deadline = now + core->config.settle_max;
}

CoreSettleState core_settle_feed(const Core *core, CoreSettle *settle, const CoreSnapshot *snapshot, double now)
{
    View view;
    uint64_t signature;
    if (core->pending.kind == PENDING_NONE)
        return CORE_SETTLE_EMPTY;
    build_view(snapshot, core->pending.workspace, &view);
    if (view.count == 0)
        return CORE_SETTLE_EMPTY;
    signature = geometry_hash(&view);
    if (settle->have_previous && settle->previous == signature)
        settle->same++;
    else
        settle->same = 0;
    settle->previous = signature;
    settle->have_previous = 1;
    if (settle->same >= 2 || now >= settle->deadline)
        return CORE_SETTLE_DONE;
    return CORE_SETTLE_WAIT;
}
