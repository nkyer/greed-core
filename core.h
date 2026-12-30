#ifndef GREED_CORE_H
#define GREED_CORE_H

#include <stddef.h>
#include <stdint.h>

#define CORE_VERSION "1.0.0"
#define CORE_ID_LEN 64
#define CORE_MAX_WINDOWS 256
#define CORE_MAX_WORKSPACES 32
#define CORE_MAX_ACTIONS 8

typedef struct Core Core;

typedef enum {
    CORE_DIRECTION_LEFT = 0,
    CORE_DIRECTION_RIGHT,
    CORE_DIRECTION_UP,
    CORE_DIRECTION_DOWN,
    CORE_DIRECTION_COUNT
} CoreDirection;

typedef enum {
    CORE_ACTION_FOCUS = 0,
    CORE_ACTION_MOVE,
    CORE_ACTION_TOGGLE_FLOATING
} CoreActionType;

typedef enum {
    CORE_COMMIT_IDLE = 0,
    CORE_COMMIT_DONE,
    CORE_COMMIT_RETRY
} CoreCommitResult;

typedef enum {
    CORE_SETTLE_WAIT = 0,
    CORE_SETTLE_DONE,
    CORE_SETTLE_EMPTY
} CoreSettleState;

typedef struct {
    char id[CORE_ID_LEN];
    char workspace[CORE_ID_LEN];
    double x;
    double y;
    double w;
    double h;
    int active;
    int visible;
    int floating;
    int minimized;
    int fullscreen;
    int scratchpad;
} CoreWindow;

typedef struct {
    const CoreWindow *windows;
    size_t count;
} CoreSnapshot;

typedef struct {
    CoreActionType type;
    char window[CORE_ID_LEN];
    CoreDirection direction;
} CoreAction;

typedef struct {
    CoreAction items[CORE_MAX_ACTIONS];
    size_t count;
    char workspace[CORE_ID_LEN];
} CorePlan;

typedef struct {
    uint64_t previous;
    int have_previous;
    int same;
    double deadline;
} CoreSettle;

typedef struct {
    double poll_interval;
    double disabled_poll_interval;
    double settle_interval;
    double settle_max;
    int stable_count;
    double max_ratio;
    double neighbor_ratio;
    double tolerance;
    double tabu_ttl;
    double pause_ttl;
    double min_gain;
    double min_help;
    int candidate_count;
    int max_reinsert_failures;
    int max_reinsert_retries;
} CoreConfig;

typedef struct {
    const char *version;
    int enabled;
    int pending;
    int reinsert_enabled;
    int reinsert_failures;
    size_t workspaces;
    size_t windows;
    double worst_ratio;
    unsigned long local_moves;
    unsigned long reinserts;
    unsigned long blocked;
    size_t tabu_entries;
    size_t log_lines;
} CoreStatus;

typedef void (*CoreLogFn)(void *userdata, const char *line);

void core_config_default(CoreConfig *config);

Core *core_create(const CoreConfig *config);
void core_destroy(Core *core);

const char *core_version(void);

void core_enable(Core *core);
void core_disable(Core *core);
int core_toggle(Core *core);
int core_is_enabled(const Core *core);

void core_get_status(const Core *core, CoreStatus *status);

void core_set_logger(Core *core, CoreLogFn fn, void *userdata);
size_t core_log_count(const Core *core);
const char *core_log_line(const Core *core, size_t index);
size_t core_get_logs(const Core *core, char *buffer, size_t size);
void core_clear_logs(Core *core);

int core_fix(Core *core);

double core_poll_interval(const Core *core);
double core_settle_interval(const Core *core);

int core_tick(Core *core, const CoreSnapshot *snapshot, double now, CorePlan *plan);
CoreCommitResult core_commit(Core *core, const CoreSnapshot *snapshot, double now, CorePlan *followup);

void core_settle_begin(const Core *core, CoreSettle *settle, double now);
CoreSettleState core_settle_feed(const Core *core, CoreSettle *settle, const CoreSnapshot *snapshot, double now);

const char *core_direction_name(CoreDirection direction);

#endif
