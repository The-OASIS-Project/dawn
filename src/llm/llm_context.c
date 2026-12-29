/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * By contributing to this project, you agree to license your contributions
 * under the GPLv3 (or any later version) or any future licenses chosen by
 * the project author(s). Contributions include any modifications,
 * enhancements, or additions to the project. These contributions become
 * part of the project and are adopted by the project author(s).
 *
 * LLM Context Management - Track context usage and auto-summarize conversations
 */

#include "llm/llm_context.h"

#include <curl/curl.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "auth/auth_db.h"
#include "config/config_parser.h"
#include "config/dawn_config.h"
#include "core/curl_buffer.h"
#include "core/session_manager.h"
#include "dawn_error.h"
#include "llm/llm_cache_monitor.h"
#include "llm/llm_capabilities.h"
#include "llm/llm_compaction.h"
#include "llm/llm_interface.h"
#include "llm/llm_local_provider.h"
#include "llm/llm_model_retire.h"
#include "llm/llm_models_toml.h"
#include "llm/llm_pricing.h"
#include "llm/llm_selection.h"
#include "llm/llm_tool_images_render.h"
#include "llm/llm_tools.h"
#include "llm/llm_turn_blocks.h"
#include "logging.h"
#include "prompts.h"
#include "toml.h"
#include "utils/string_utils.h"


/* =============================================================================
 * Configuration Access
 * ============================================================================= */

extern dawn_config_t g_config;

#include "tools/time_utils.h"

/* =============================================================================
 * Model Context Size Lookup Table
 * ============================================================================= */

typedef struct {
   const char *model_prefix; /* Model name prefix to match */
   int context_size;         /* Context size in tokens */
} model_context_entry_t;

/* Model context-window registry, loaded from models.toml at init (see
 * load_model_registry).  NULL when the file is absent or a provider table is
 * empty — lookup_model_context() then returns 0 and the caller applies the
 * per-provider default (conservative for modern models; legacy sub-128K models
 * need this file, see models.toml).  Each array is heap-allocated, sorted by
 * prefix length (longest first, so the most-specific prefix matches), and
 * NULL-terminated.  Set once on the startup thread before any lookup and
 * read-only afterward, so reads need no lock.  Freed in llm_context_cleanup(). */
static model_context_entry_t *s_openai_models = NULL;
static model_context_entry_t *s_claude_models = NULL;
static model_context_entry_t *s_gemini_models = NULL;

/* =============================================================================
 * Module State
 * ============================================================================= */

/* Re-query local context size every 5 minutes (matches model list TTL) */
#define LLM_CONTEXT_LOCAL_TTL 300

/* OpenRouter model catalog is stable (vendors rarely change context_length on a
 * shipped model), so refresh it on a longer cadence than the local /props poll. */
#define LLM_CONTEXT_OPENROUTER_TTL 3600 /* Re-fetch /api/v1/models hourly */
#define LLM_CONTEXT_OPENROUTER_MAX_MODELS \
   256                                      /* Cache capacity (catalog is ~400; we keep first N) */
#define LLM_CONTEXT_OPENROUTER_SLUG_MAX 128 /* Max "vendor/model" slug length stored */

/* One cached OpenRouter catalog entry: slug -> context_length */
typedef struct {
   char slug[LLM_CONTEXT_OPENROUTER_SLUG_MAX];
   int context_length;
} openrouter_model_entry_t;

static struct {
   bool initialized;
   int local_context_size;            /* Cached context size */
   bool local_context_queried;        /* True if we've queried local LLM */
   bool local_context_authoritative;  /* True if from runtime source (not model max/default) */
   bool local_context_querying;       /* True if a thread is currently doing HTTP refresh */
   time_t local_context_queried_at;   /* When context was last queried (for TTL) */
   uint32_t local_context_generation; /* Incremented on invalidation, detects stale writes */

   /* OpenRouter /api/v1/models catalog cache (used only under gateway mode) */
   openrouter_model_entry_t or_models[LLM_CONTEXT_OPENROUTER_MAX_MODELS];
   int or_model_count;   /* Number of valid entries in or_models */
   bool or_queried;      /* True once a fetch has populated (or attempted to populate) the cache */
   bool or_querying;     /* True while a thread is fetching the catalog (single-flight) */
   time_t or_queried_at; /* When the catalog was last fetched (for TTL) */

   pthread_mutex_t mutex; /* Protects state */
} s_state = {
   .initialized = false,
   .local_context_size = LLM_CONTEXT_DEFAULT_LOCAL,
   .local_context_queried = false,
   .local_context_authoritative = false,
   .local_context_querying = false,
   .local_context_queried_at = 0,
   .local_context_generation = 0,
   .or_model_count = 0,
   .or_queried = false,
   .or_querying = false,
   .or_queried_at = 0,
};

/* A model, for its token density. */
typedef struct {
   llm_type_t type;
   cloud_provider_t provider;
   char model[64];
} llm_model_key_t;

/* Each model's density (llm_compaction.h), learned from its requests. */
#define MAX_MODEL_FACTORS 16
typedef struct {
   llm_model_key_t key;
   float factor;
   int samples;
   uint64_t touched;
} model_factor_t;
static model_factor_t s_model_factors[MAX_MODEL_FACTORS];
static int s_model_factor_count = 0;
static uint64_t s_touch_seq = 0;

/* Per-session token tracking */
typedef struct {
   uint32_t session_id;
   int last_prompt_tokens;
   int last_completion_tokens;
   int total_prompt_tokens;
   int total_completion_tokens;
   int last_cached_tokens;      /* Cache-read prompt tokens from the last sub-call */
   int last_cache_write_tokens; /* Cache-write prompt tokens from the last sub-call (GPT-5.6+) */
   int last_saved_input_tokens; /* Provider-discounted net input tokens saved (may be negative) */
   char last_cache_state[16];   /* The last call's cache state (llm_cache_state_name) */
   int last_window;             /* The window of the model that made the last call */
   bool turn_measured;          /* A call this turn set last_prompt_tokens */
   uint64_t touched;            /* when last used (a sequence): the oldest is reused */

   /* Calibration (llm_compaction.h).  The request on its way (set when it is
    * sent, taken when its usage comes back); the last one's estimate and model,
    * paired with last_prompt_tokens (the fixed part); and the baseline a
    * model's density is sampled against: a measured request of the same model
    * and conversation, kept until the history grows enough to tell. */
   int pending_estimate;
   llm_model_key_t pending_model;
   bool has_last;
   int last_estimate;
   llm_model_key_t last_model;
   bool has_base;
   int base_prompt;
   int base_estimate;
   llm_model_key_t base_model;
   int64_t base_conv;
} session_token_tracking_t;

#define MAX_TRACKED_SESSIONS 16
static session_token_tracking_t s_session_tokens[MAX_TRACKED_SESSIONS];
static int s_session_token_count = 0;

/* =============================================================================
 * CURL Response Buffer - Uses shared curl_buffer.h
 * ============================================================================= */

#define LLM_CONTEXT_MAX_RESPONSE_SIZE (64 * 1024) /* 64KB max response */

/* The OpenRouter /api/v1/models catalog is large (hundreds of KB — ~400 models
 * with rich metadata), so it needs a much bigger cap than the local /props poll
 * or the body would be truncated and json-c parse would fail. */
#define LLM_CONTEXT_OPENROUTER_MAX_RESPONSE_SIZE (2 * 1024 * 1024) /* 2MB max catalog response */
#define LLM_CONTEXT_OPENROUTER_MODELS_URL "https://openrouter.ai/api/v1/models"

/* =============================================================================
 * Lifecycle Functions
 * ============================================================================= */

/* =============================================================================
 * models.toml registry loader
 * ============================================================================= */

/* qsort comparator: longest prefix first, so lookup_model_context() (a linear
 * first-match scan) returns the most-specific match. */
static int model_entry_cmp_desc(const void *a, const void *b) {
   const model_context_entry_t *ea = a;
   const model_context_entry_t *eb = b;
   size_t la = ea->model_prefix ? strlen(ea->model_prefix) : 0;
   size_t lb = eb->model_prefix ? strlen(eb->model_prefix) : 0;
   if (la < lb) {
      return 1;
   }
   if (la > lb) {
      return -1;
   }
   return 0;
}

/* Load one [provider] table (a map of "prefix" = <int tokens>) into a heap array,
 * sorted longest-prefix-first and NULL-terminated.  Returns NULL for a missing or
 * empty table (caller then falls back to the per-provider default). */
static model_context_entry_t *load_provider_table(toml_table_t *root, const char *provider) {
   toml_table_t *tab = root ? toml_table_in(root, provider) : NULL;
   if (!tab) {
      return NULL;
   }
   int nkval = toml_table_nkval(tab);
   if (nkval <= 0) {
      return NULL;
   }
   model_context_entry_t *arr = calloc((size_t)nkval + 1, sizeof(*arr)); /* +1 NULL sentinel */
   if (!arr) {
      return NULL;
   }
   /* Iterate every key (toml_key_in returns NULL past the end) rather than the
    * first nkval slots — tomlc99 does not group keys by type, so a stray sub-table
    * could otherwise shadow a real "prefix" = <int> entry. Non-int keys are skipped
    * via toml_int_in().ok, and int keys are a subset of the nkval kvals, so `count`
    * can never exceed the allocation. */
   int count = 0;
   const char *key = NULL;
   for (int i = 0; (key = toml_key_in(tab, i)) != NULL; i++) {
      if (!*key) {
         continue;
      }
      toml_datum_t d = toml_int_in(tab, key);
      if (!d.ok || d.u.i <= 0 || d.u.i > INT_MAX) {
         continue;
      }
      char *pfx = strdup(key);
      if (!pfx) {
         continue;
      }
      arr[count].model_prefix = pfx;
      arr[count].context_size = (int)d.u.i;
      count++;
   }
   if (count == 0) {
      free(arr);
      return NULL;
   }
   arr[count].model_prefix = NULL; /* sentinel (calloc already zeroed) */
   qsort(arr, (size_t)count, sizeof(*arr), model_entry_cmp_desc);
   return arr;
}

/* Free a heap model table and NULL the pointer. */
static void free_model_table(model_context_entry_t **arr) {
   if (!arr || !*arr) {
      return;
   }
   for (int i = 0; (*arr)[i].model_prefix != NULL; i++) {
      free((void *)(*arr)[i].model_prefix);
   }
   free(*arr);
   *arr = NULL;
}

/* One configured model that is retired: it is replaced at each call, but the
 * setting should be changed. */
static void warn_if_retired(const char *where,
                            const char *provider_name,
                            const char *model,
                            time_t now) {
   llm_type_t type;
   cloud_provider_t provider;
   if (!model || !model[0] ||
       cloud_provider_from_string(provider_name, &type, &provider) != SUCCESS ||
       type != LLM_CLOUD) {
      return;
   }
   if (strcmp(llm_cloud_url(provider), llm_builtin_url(provider)) != 0) {
      return; /* a custom endpoint: its model ids are the user's own names, kept */
   }
   const char *by = llm_model_replacement(provider, model, now);
   if (by) {
      OLOG_WARNING("Settings: %s names %s, which %s retired; %s answers instead. Choose another.",
                   where, model, cloud_provider_display_name(provider), by);
   }
}

/* Configured models that are retired: every model list, and the extraction,
 * compaction and silent-observe models. */
static void warn_retired_models(void) {
   const time_t now = time(NULL);
   const llm_cloud_config_t *c = &g_config.llm.cloud;
   for (int i = 0; i < c->openai_models_count; i++) {
      warn_if_retired("the OpenAI model list", "openai", c->openai_models[i], now);
   }
   for (int i = 0; i < c->claude_models_count; i++) {
      warn_if_retired("the Claude model list", "claude", c->claude_models[i], now);
   }
   for (int i = 0; i < c->gemini_models_count; i++) {
      warn_if_retired("the Gemini model list", "gemini", c->gemini_models[i], now);
   }
   for (int i = 0; i < c->openrouter_models_count; i++) {
      warn_if_retired("the OpenRouter model list", "openrouter", c->openrouter_models[i], now);
   }
   warn_if_retired("[memory] extraction_model", g_config.memory.extraction_provider,
                   g_config.memory.extraction_model, now);
   if (!g_config.llm.compact_use_session) {
      warn_if_retired("[llm] compact_model", g_config.llm.compact_provider,
                      g_config.llm.compact_model, now);
   }
   warn_if_retired("[llm.silent_observe] model", g_config.llm.silent_observe.provider,
                   g_config.llm.silent_observe.model, now);
}

/* Load the model reference tables from models.toml: the context windows here,
 * pricing and reasoning capabilities in their modules.  Each table comes
 * from the disk copy when it has it, else from the shipped copy compiled in. */
static void load_model_registry(void) {
   llm_models_toml_t m;
   llm_models_toml_open(&m);
   s_openai_models = load_provider_table(llm_models_toml_root_for(&m, "openai"), "openai");
   s_claude_models = load_provider_table(llm_models_toml_root_for(&m, "anthropic"), "anthropic");
   s_gemini_models = load_provider_table(llm_models_toml_root_for(&m, "gemini"), "gemini");
   llm_pricing_load_registry(llm_models_toml_root_for(&m, "pricing"));
   llm_capabilities_load_registry(llm_models_toml_root_for(&m, "thinking"));
   llm_capabilities_load_mid_system(llm_models_toml_root_for(&m, "mid_system"));
   llm_capabilities_load_inline_tools(llm_models_toml_root_for(&m, "inline_tools"));
   llm_capabilities_load_image_limits(llm_models_toml_root_for(&m, "max_request_images"));
   llm_model_retire_load(llm_models_toml_root_for(&m, "retired"));
   warn_retired_models();
   OLOG_INFO("llm_context: loaded the model registry (%s)",
             m.disk ? m.path : "built-in models.toml");
   llm_models_toml_close(&m);
}

int llm_context_init(void) {
   if (s_state.initialized) {
      return 0;
   }

   if (pthread_mutex_init(&s_state.mutex, NULL) != 0) {
      OLOG_ERROR("llm_context: Failed to initialize mutex");
      return 1;
   }

   s_state.local_context_size = LLM_CONTEXT_DEFAULT_LOCAL;
   s_state.local_context_queried = false;
   s_state.local_context_querying = false;
   s_state.local_context_queried_at = 0;
   s_state.local_context_generation = 0;
   s_session_token_count = 0;
   memset(s_session_tokens, 0, sizeof(s_session_tokens));
   s_model_factor_count = 0;
   memset(s_model_factors, 0, sizeof(s_model_factors));

   /* Load per-model context windows from models.toml (best-effort; missing file
    * just means the conservative per-provider defaults are used). */
   load_model_registry();

   s_state.initialized = true;
   OLOG_INFO("llm_context: Initialized (default local context: %d)", s_state.local_context_size);

   return 0;
}

void llm_context_cleanup(void) {
   if (!s_state.initialized) {
      return;
   }

   /* Lock-free readers (lookup_model_context) must be quiesced before this frees
    * the tables — i.e. LLM worker threads joined before cleanup, the same
    * invariant the s_state.mutex teardown below already relies on. */
   free_model_table(&s_openai_models);
   free_model_table(&s_claude_models);
   free_model_table(&s_gemini_models);
   llm_pricing_free_registry();
   llm_capabilities_free_registry();

   pthread_mutex_destroy(&s_state.mutex);
   s_state.initialized = false;
   OLOG_INFO("llm_context: Cleaned up");
}

/* =============================================================================
 * Context Size Functions
 * ============================================================================= */

/**
 * @brief Look up context size from model table
 */
static int lookup_model_context(const model_context_entry_t *table, const char *model) {
   if (!model || !table) {
      return 0;
   }

   for (int i = 0; table[i].model_prefix != NULL; i++) {
      if (strncasecmp(model, table[i].model_prefix, strlen(table[i].model_prefix)) == 0) {
         return table[i].context_size;
      }
   }

   return 0; /* Not found */
}

void llm_context_refresh_local(void) {
   pthread_mutex_lock(&s_state.mutex);
   s_state.local_context_queried = false;
   s_state.local_context_authoritative = false;
   s_state.local_context_queried_at = 0;
   s_state.local_context_generation++;
   pthread_mutex_unlock(&s_state.mutex);
   OLOG_INFO("llm_context: Local context cache invalidated, will re-query on next use");
}

/* =============================================================================
 * OpenRouter Model Catalog (gateway mode — exact context_length per slug)
 * ============================================================================= */

/**
 * @brief Fetch the OpenRouter model catalog and populate the slug->context cache.
 *
 * GETs https://openrouter.ai/api/v1/models, parses data[].id + data[].context_length
 * with json-c, and fills s_state.or_models[]. The endpoint is public: no key is
 * sent (it would go to OpenRouter whatever provider is selected). Graceful: on curl error /
 * parse failure, leaves the cache empty and returns FAILURE — callers then fall
 * back to the offline vendor-strip probe, so there is no regression when offline.
 *
 * Must be called WITHOUT s_state.mutex held (does network I/O); it takes the mutex
 * only at the end to swap in the parsed results.
 */
static int llm_context_query_openrouter_models(void) {
   CURL *curl = curl_easy_init();
   if (!curl) {
      OLOG_WARNING("llm_context: Failed to init CURL for OpenRouter /models query");
      return FAILURE;
   }

   curl_buffer_t response;
   curl_buffer_init_with_max(&response, LLM_CONTEXT_OPENROUTER_MAX_RESPONSE_SIZE);

   curl_easy_setopt(curl, CURLOPT_URL, LLM_CONTEXT_OPENROUTER_MODELS_URL);
   curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_buffer_write_callback);
   curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
   curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
   curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);

   CURLcode res = curl_easy_perform(curl);
   curl_easy_cleanup(curl);

   if (res != CURLE_OK) {
      OLOG_WARNING("llm_context: Failed to query OpenRouter /models: %s", curl_easy_strerror(res));
      curl_buffer_free(&response);
      return FAILURE;
   }

   if (!response.data) {
      curl_buffer_free(&response);
      return FAILURE;
   }

   struct json_object *root = json_tokener_parse(response.data);
   curl_buffer_free(&response);

   if (!root) {
      OLOG_WARNING("llm_context: Failed to parse OpenRouter /models response");
      return FAILURE;
   }

   struct json_object *data = NULL;
   if (!json_object_object_get_ex(root, "data", &data) ||
       !json_object_is_type(data, json_type_array)) {
      OLOG_WARNING("llm_context: OpenRouter /models response missing 'data' array");
      json_object_put(root);
      return FAILURE;
   }

   /* Parse into a local table first, then swap in under the mutex. */
   static openrouter_model_entry_t parsed[LLM_CONTEXT_OPENROUTER_MAX_MODELS];
   int parsed_count = 0;

   int n = json_object_array_length(data);
   for (int i = 0; i < n && parsed_count < LLM_CONTEXT_OPENROUTER_MAX_MODELS; i++) {
      struct json_object *entry = json_object_array_get_idx(data, i);
      struct json_object *id_obj = NULL;
      struct json_object *ctx_obj = NULL;

      if (!json_object_object_get_ex(entry, "id", &id_obj)) {
         continue;
      }
      if (!json_object_object_get_ex(entry, "context_length", &ctx_obj)) {
         continue;
      }

      const char *id = json_object_get_string(id_obj);
      int ctx_len = json_object_get_int(ctx_obj);
      if (!id || id[0] == '\0' || ctx_len <= 0) {
         continue;
      }

      safe_strncpy(parsed[parsed_count].slug, id, sizeof(parsed[parsed_count].slug));
      parsed[parsed_count].context_length = ctx_len;
      parsed_count++;
   }

   json_object_put(root);

   if (parsed_count == 0) {
      OLOG_WARNING("llm_context: OpenRouter /models returned no usable entries");
      return FAILURE;
   }

   /* Swap the parsed catalog into the shared cache under the mutex. */
   pthread_mutex_lock(&s_state.mutex);
   memcpy(s_state.or_models, parsed, sizeof(openrouter_model_entry_t) * parsed_count);
   s_state.or_model_count = parsed_count;
   pthread_mutex_unlock(&s_state.mutex);

   OLOG_INFO("llm_context: Cached %d OpenRouter model context sizes", parsed_count);
   return SUCCESS;
}

/**
 * @brief Look up a model's context_length from the OpenRouter catalog cache.
 *
 * Exact, case-insensitive match on the full "vendor/model" slug.
 *
 * @param slug OpenRouter model id (e.g. "deepseek/deepseek-chat")
 * @return context_length in tokens, or 0 on miss / empty cache.
 *         Caller must hold s_state.mutex.
 */
static int openrouter_lookup_context(const char *slug) {
   if (!slug || slug[0] == '\0') {
      return 0;
   }
   for (int i = 0; i < s_state.or_model_count; i++) {
      if (strcasecmp(slug, s_state.or_models[i].slug) == 0) {
         return s_state.or_models[i].context_length;
      }
   }
   return 0;
}

int llm_context_get_size(llm_type_t type, cloud_provider_t provider, const char *model) {
   if (type == LLM_LOCAL) {
      pthread_mutex_lock(&s_state.mutex);

      /* Check if we need to query: first time or TTL expired */
      time_t now = time(NULL);
      bool ttl_expired = s_state.local_context_queried &&
                         (now - s_state.local_context_queried_at) >= LLM_CONTEXT_LOCAL_TTL;
      bool need_query = !s_state.local_context_queried || ttl_expired;

      /* Single-flight guard: if another thread is already querying, skip */
      if (need_query && !s_state.local_context_querying) {
         s_state.local_context_querying = true;
         uint32_t gen_before = s_state.local_context_generation;
         int old_size = s_state.local_context_size;

         const char *endpoint = g_config.llm.local.endpoint[0] != '\0' ? g_config.llm.local.endpoint
                                                                       : "http://127.0.0.1:8080";
         const char *local_model = g_config.llm.local.model;
         if ((!local_model || local_model[0] == '\0') && model && model[0] != '\0') {
            local_model = model;
         }

         /* Release mutex during HTTP call to avoid blocking other threads */
         pthread_mutex_unlock(&s_state.mutex);
         int new_size = llm_local_query_context_size(endpoint, local_model);
         pthread_mutex_lock(&s_state.mutex);

         s_state.local_context_querying = false;

         /* If state was invalidated while we were doing HTTP, discard result —
          * the next caller will re-query with the updated config */
         if (s_state.local_context_generation != gen_before) {
            OLOG_INFO("llm_context: Discarding stale TTL refresh (generation changed)");
         } else if (new_size == LLM_CONTEXT_DEFAULT_LOCAL &&
                    old_size != LLM_CONTEXT_DEFAULT_LOCAL && ttl_expired) {
            /* Server-down tolerance: keep old value during brief restart */
            OLOG_WARNING("llm_context: Local server unreachable during TTL refresh, "
                         "keeping cached context size %d",
                         old_size);
            s_state.local_context_queried_at = now;
         } else {
            if (ttl_expired && new_size != old_size) {
               OLOG_WARNING("llm_context: Local context size changed: %d -> %d tokens", old_size,
                            new_size);
            }
            s_state.local_context_size = new_size;
            s_state.local_context_queried = true;
            s_state.local_context_queried_at = now;
            s_state.local_context_authoritative = (llm_local_get_provider() !=
                                                   LOCAL_PROVIDER_OLLAMA);
         }
      }

      int size = s_state.local_context_size;
      pthread_mutex_unlock(&s_state.mutex);
      return size;
   }

   /* Cloud LLM - use lookup table */
   int size = 0;

   if (provider == CLOUD_PROVIDER_OPENAI) {
      size = lookup_model_context(s_openai_models, model);
      if (size == 0) {
         size = LLM_CONTEXT_DEFAULT_OPENAI;
      }
   } else if (provider == CLOUD_PROVIDER_CLAUDE) {
      size = lookup_model_context(s_claude_models, model);
      if (size == 0) {
         size = LLM_CONTEXT_DEFAULT_CLAUDE;
      }
   } else if (provider == CLOUD_PROVIDER_GEMINI) {
      size = lookup_model_context(s_gemini_models, model);
      if (size == 0) {
         size = LLM_CONTEXT_DEFAULT_GEMINI;
      }
   } else if (provider == CLOUD_PROVIDER_OPENROUTER) {
      /* OpenRouter IDs are "vendor/model".  PRIMARY: look the exact slug up in the
       * fetched /api/v1/models catalog (querying/refreshing it on a TTL).  This is
       * the only source that's correct for OpenRouter-only vendors (mistralai/
       * deepseek/qwen/meta-llama) and any slug that doesn't prefix-match our direct
       * tables. */
      pthread_mutex_lock(&s_state.mutex);

      time_t now = time(NULL);
      bool ttl_expired = s_state.or_queried &&
                         (now - s_state.or_queried_at) >= LLM_CONTEXT_OPENROUTER_TTL;
      bool need_query = !s_state.or_queried || ttl_expired;

      /* Single-flight guard: only one thread fetches the (large) catalog at a time. */
      if (need_query && !s_state.or_querying) {
         s_state.or_querying = true;
         pthread_mutex_unlock(&s_state.mutex);

         /* Network I/O without the mutex held; the fetch swaps results in under it. */
         (void)llm_context_query_openrouter_models();

         pthread_mutex_lock(&s_state.mutex);
         s_state.or_querying = false;
         /* Mark queried regardless of outcome so a hard failure doesn't stampede
          * every turn; the TTL gates the next retry. */
         s_state.or_queried = true;
         s_state.or_queried_at = now;
      }

      size = openrouter_lookup_context(model);
      pthread_mutex_unlock(&s_state.mutex);

      /* FALLBACK (offline / cache miss / pre-fetch): strip the vendor prefix and
       * probe the known direct tables, then a conservative default.  Preserves the
       * old behavior so there's no regression when the catalog is unavailable. */
      if (size == 0) {
         const char *bare = model ? strrchr(model, '/') : NULL;
         bare = bare ? bare + 1 : model;
         size = lookup_model_context(s_openai_models, bare);
         if (size == 0) {
            size = lookup_model_context(s_claude_models, bare);
         }
         if (size == 0) {
            size = lookup_model_context(s_gemini_models, bare);
         }
         if (size == 0) {
            size = LLM_CONTEXT_DEFAULT_OPENAI; /* conservative 128K default */
         }
      }
   } else {
      size = LLM_CONTEXT_DEFAULT_OPENAI; /* Fallback for unknown providers */
   }

   return size;
}

/* =============================================================================
 * Token Tracking Functions
 * ============================================================================= */

/**
 * @brief Find or create token tracking entry for session
 */
static session_token_tracking_t *get_session_tracking(uint32_t session_id, bool create) {
   for (int i = 0; i < s_session_token_count; i++) {
      if (s_session_tokens[i].session_id == session_id) {
         s_session_tokens[i].touched = ++s_touch_seq;
         return &s_session_tokens[i];
      }
   }

   if (!create) {
      return NULL;
   }

   /* A free entry, or the one used longest ago (sessions come and go: every
    * reconnect and background job is a new one). */
   session_token_tracking_t *entry = NULL;
   if (s_session_token_count < MAX_TRACKED_SESSIONS) {
      entry = &s_session_tokens[s_session_token_count++];
   } else {
      entry = &s_session_tokens[0];
      for (int i = 1; i < MAX_TRACKED_SESSIONS; i++) {
         if (s_session_tokens[i].touched < entry->touched) {
            entry = &s_session_tokens[i];
         }
      }
   }
   memset(entry, 0, sizeof(*entry));
   entry->session_id = session_id;
   entry->touched = ++s_touch_seq;
   return entry;
}

static void model_key(llm_model_key_t *key,
                      llm_type_t type,
                      cloud_provider_t provider,
                      const char *model) {
   memset(key, 0, sizeof(*key));
   key->type = type;
   key->provider = type == LLM_LOCAL ? CLOUD_PROVIDER_NONE : provider;
   /* No model named: the provider's default, as the call resolves it. */
   if (!model || !model[0]) {
      model = llm_get_model_name();
   }
   snprintf(key->model, sizeof(key->model), "%s", model ? model : "");
}

static bool same_model(const llm_model_key_t *a, const llm_model_key_t *b) {
   return a->type == b->type && a->provider == b->provider && strcmp(a->model, b->model) == 0;
}

/* Caller holds s_state.mutex.  @p key's density entry (made when @p create). */
static model_factor_t *model_factor_locked(const llm_model_key_t *key, bool create) {
   for (int i = 0; i < s_model_factor_count; i++) {
      if (same_model(&s_model_factors[i].key, key)) {
         s_model_factors[i].touched = ++s_touch_seq;
         return &s_model_factors[i];
      }
   }
   if (!create) {
      return NULL;
   }
   model_factor_t *f = NULL;
   if (s_model_factor_count < MAX_MODEL_FACTORS) {
      f = &s_model_factors[s_model_factor_count++];
   } else {
      f = &s_model_factors[0];
      for (int i = 1; i < MAX_MODEL_FACTORS; i++) {
         if (s_model_factors[i].touched < f->touched) {
            f = &s_model_factors[i];
         }
      }
   }
   memset(f, 0, sizeof(*f));
   f->key = *key;
   f->factor = 1.0f;
   f->touched = ++s_touch_seq;
   return f;
}

/* Caller holds s_state.mutex.  @p key's density (1 until one is learned). */
static float factor_locked(const llm_model_key_t *key) {
   const model_factor_t *f = model_factor_locked(key, false);
   return f && f->samples > 0 ? f->factor : 1.0f;
}

/* Caller holds s_state.mutex.  The noted request came back at @p prompt
 * tokens, in conversation @p conv: a density sample when it grew enough over
 * the baseline (same model, same conversation: their fixed part cancels out),
 * and the pairing the fixed part is read from. */
static void calibrate_locked(session_token_tracking_t *t, int prompt, int64_t conv) {
   const int estimate = t->pending_estimate;
   bool rebase = true;
   if (t->has_base && same_model(&t->base_model, &t->pending_model) && t->base_conv == conv) {
      const int d_estimate = estimate - t->base_estimate;
      const int d_prompt = prompt - t->base_prompt;
      if (d_estimate >= LLM_COMPACTION_FACTOR_MIN_GROWTH && d_prompt > 0) {
         model_factor_t *f = model_factor_locked(&t->pending_model, true);
         if (f) {
            f->factor = llm_compaction_factor_update(f->factor, f->samples, d_prompt, d_estimate);
            f->samples++;
         }
      } else if (d_estimate >= 0 && d_prompt >= 0) {
         rebase = false; /* too little growth yet: it accumulates */
      }
   }
   if (rebase) {
      t->has_base = true;
      t->base_prompt = prompt;
      t->base_estimate = estimate;
      t->base_model = t->pending_model;
      t->base_conv = conv;
   }
   t->has_last = true;
   t->last_estimate = estimate;
   t->last_model = t->pending_model;
   t->pending_estimate = 0;
}

static __thread uint32_t t_usage_session = LLM_USAGE_NO_SESSION;

uint32_t llm_context_set_usage_session(uint32_t session_id) {
   const uint32_t previous = t_usage_session;
   t_usage_session = session_id;
   return previous;
}

uint32_t llm_context_usage_session(const session_t *session) {
   if (session) {
      return session->session_id;
   }
   return t_usage_session;
}

void llm_context_update_usage(uint32_t session_id, const llm_usage_report_t *usage) {
   if (!usage) {
      return;
   }
   const int prompt_tokens = usage->prompt_tokens;
   const int completion_tokens = usage->completion_tokens;
   const int cached_tokens = usage->cached_tokens;
   const int cache_write_tokens = usage->cache_write_tokens;
   /* Every call gets its "LLM cache:" record.  A tagged side call (extraction,
    * compaction, a tool's helper call) under a session counts toward the
    * session's totals and query stats, but isn't its context size: it must not
    * replace the session's last-call numbers, the WebUI gauge or the "Context:"
    * line, which belong to the conversation's own calls. */
   llm_cache_record_t rec;
   llm_cache_monitor_record(session_id, usage, &rec);
   const bool sets_context = llm_call_kind_sets_context(rec.kind);
   /* Derive the provider-discounted savings here (pure, no shared state) so it is
    * computed once at the token-producing site where the provider is unambiguous. */
   const int saved_input_tokens = llm_cache_saved_input_tokens(usage->type, usage->provider,
                                                               rec.model[0] ? rec.model
                                                                            : llm_get_model_name(),
                                                               cached_tokens, cache_write_tokens);

   pthread_mutex_lock(&s_state.mutex);

   /* A call on no session's behalf (extraction, a detached side call) adds to
    * no session's totals. */
   session_token_tracking_t *tracking = session_id == LLM_USAGE_NO_SESSION
                                            ? NULL
                                            : get_session_tracking(session_id, true);
   if (tracking) {
      tracking->total_prompt_tokens += prompt_tokens;
      tracking->total_completion_tokens += completion_tokens;
      if (sets_context && tracking->pending_estimate > 0) {
         calibrate_locked(tracking, prompt_tokens, rec.conversation_id);
      } else if (sets_context) {
         /* A count with no estimate to pair it with (a call that wasn't
          * noted): neither the fixed part nor a sample can be read from it. */
         tracking->has_last = false;
         tracking->has_base = false;
      }
      if (sets_context) {
         tracking->last_prompt_tokens = prompt_tokens;
         tracking->turn_measured = true;
         tracking->last_completion_tokens = completion_tokens;
         tracking->last_cached_tokens = cached_tokens;
         tracking->last_cache_write_tokens = cache_write_tokens;
         tracking->last_saved_input_tokens = saved_input_tokens;
         safe_strscpy(tracking->last_cache_state,
                      rec.classified ? llm_cache_state_name(rec.state) : "untracked");
      }
   }

   /* Check if we need to re-query Ollama context. Set authoritative=true under
    * mutex BEFORE releasing, so only one thread attempts the HTTP refresh (M1). */
   bool need_ollama_refresh = !s_state.local_context_authoritative &&
                              llm_local_get_provider() == LOCAL_PROVIDER_OLLAMA;
   if (need_ollama_refresh) {
      s_state.local_context_authoritative = true; /* Claim refresh slot */
   }

   pthread_mutex_unlock(&s_state.mutex);

   /* For Ollama: re-query context size once after first LLM response.
    * The model is now guaranteed loaded, so /api/ps will return the runtime
    * context_length from Ollama's settings (not the model's theoretical max).
    * Done outside mutex to avoid blocking other threads during HTTP call. */
   if (need_ollama_refresh) {
      const char *endpoint = g_config.llm.local.endpoint[0] != '\0' ? g_config.llm.local.endpoint
                                                                    : "http://127.0.0.1:8080";
      /* Use session model if global config model is empty (user picked model via WebUI) */
      const char *local_model = g_config.llm.local.model;
      if (!local_model || local_model[0] == '\0') {
         session_t *session = session_get_command_context();
         if (session) {
            session_llm_config_t scfg = { 0 };
            session_get_llm_config(session, &scfg);
            if (scfg.model[0] != '\0') {
               local_model = scfg.model;
            }
         }
      }
      int refreshed = llm_local_query_context_size(endpoint, local_model);
      if (refreshed != LLM_CONTEXT_DEFAULT_LOCAL) {
         pthread_mutex_lock(&s_state.mutex);
         s_state.local_context_size = refreshed;
         s_state.local_context_queried_at = time(NULL);
         pthread_mutex_unlock(&s_state.mutex);
         OLOG_INFO("llm_context: Refreshed Ollama runtime context: %d tokens", refreshed);
      } else {
         /* HTTP call failed — release the claim so a future call retries */
         pthread_mutex_lock(&s_state.mutex);
         s_state.local_context_authoritative = false;
         pthread_mutex_unlock(&s_state.mutex);
         OLOG_WARNING("llm_context: Ollama context refresh failed, will retry");
      }
   }

   /* The context window: only for the conversation's own calls (a side call's
    * prompt isn't the conversation's size). */
   if (sets_context) {
      /* Log context usage with threshold check: against the window of the model
       * that made this call (not the daemon's default, which a session or turn may
       * have switched away from). */
      llm_type_t type = usage->type;
      cloud_provider_t provider = usage->provider;
      int context_size = llm_context_get_size(type, provider,
                                              rec.model[0] ? rec.model : llm_get_model_name());
      /* The window this call ran in (a local fallback's, not the session's
       * cloud model's), for the numbers a turn reports. */
      pthread_mutex_lock(&s_state.mutex);
      session_token_tracking_t *tracked = session_id == LLM_USAGE_NO_SESSION
                                              ? NULL
                                              : get_session_tracking(session_id, false);
      if (tracked) {
         tracked->last_window = context_size;
      }
      pthread_mutex_unlock(&s_state.mutex);
      float usage_pct = (context_size > 0) ? (float)prompt_tokens / (float)context_size * 100.0f
                                           : 0;
      float threshold = llm_context_hard_threshold();
      float threshold_pct = threshold * 100.0f;

      OLOG_INFO("Context: %d/%d tokens (%.1f%%), threshold: %.0f%%", prompt_tokens, context_size,
                usage_pct, threshold_pct);

      if (usage_pct >= threshold_pct) {
         /* Normal: compaction happens at a turn seam, never mid-turn. */
         OLOG_INFO(
             "Context at %.1f%%, past the hard threshold (%.0f%%): the next turn compacts the "
             "history first",
             usage_pct, threshold_pct);
      }
   }

   /* Record query metrics to session (persisted to database per-query) */
   session_t *session = session_get_command_context();
   if (session) {
      /* Build provider name string */
      const char *provider_name = usage->type == LLM_LOCAL
                                      ? "local"
                                      : cloud_provider_to_string(usage->provider);

      /* Get timing from session streaming metrics */
      double ttft_ms = 0.0;
      double total_ms = 0.0;
      if (session->stream_start_ms > 0) {
         uint64_t now_ms = get_time_ms();
         total_ms = (double)(now_ms - session->stream_start_ms);
         if (session->first_token_ms > 0) {
            ttft_ms = (double)(session->first_token_ms - session->stream_start_ms);
         }
      }

      session_record_query(session, provider_name, (uint64_t)prompt_tokens,
                           (uint64_t)completion_tokens, (uint64_t)cached_tokens, ttft_ms, total_ms,
                           false /* is_error */);
   }
}

void llm_context_get_last_cache(uint32_t session_id, llm_cache_snapshot_t *out) {
   if (!out) {
      return;
   }
   llm_cache_snapshot_t snap = { 0 };
   pthread_mutex_lock(&s_state.mutex);
   session_token_tracking_t *tracking = get_session_tracking(session_id, false);
   if (tracking) {
      snap.prompt_tokens = tracking->last_prompt_tokens;
      snap.cached_tokens = tracking->last_cached_tokens;
      snap.cache_write_tokens = tracking->last_cache_write_tokens;
      snap.saved_input_tokens = tracking->last_saved_input_tokens;
      safe_strscpy(snap.cache_state, tracking->last_cache_state);
   }
   pthread_mutex_unlock(&s_state.mutex);
   *out = snap;
}

void llm_context_reset_turn_cache(uint32_t session_id) {
   pthread_mutex_lock(&s_state.mutex);
   /* create=false: a session with no tracking slot yet has nothing to carry over
    * (a fresh slot is created zeroed by the next update_usage). */
   session_token_tracking_t *tracking = get_session_tracking(session_id, false);
   if (tracking) {
      tracking->last_cached_tokens = 0;
      tracking->last_cache_write_tokens = 0;
      tracking->last_saved_input_tokens = 0;
      tracking->last_cache_state[0] = '\0';
      tracking->turn_measured = false;
   }
   pthread_mutex_unlock(&s_state.mutex);
}

int llm_context_get_turn_usage(uint32_t session_id, int *current_out, int *max_out) {
   if (!current_out || !max_out) {
      return 1;
   }
   int rc = 1;
   pthread_mutex_lock(&s_state.mutex);
   session_token_tracking_t *tracking = get_session_tracking(session_id, false);
   if (tracking && tracking->turn_measured && tracking->last_prompt_tokens > 0 &&
       tracking->last_window > 0) {
      *current_out = tracking->last_prompt_tokens;
      *max_out = tracking->last_window;
      rc = 0;
   }
   pthread_mutex_unlock(&s_state.mutex);
   return rc;
}

int llm_context_estimate_tokens(struct json_object *history) {
   if (!history || !json_object_is_type(history, json_type_array))
      return 0;
   return llm_compaction_estimate_range(history, 0, json_object_array_length(history));
}

int llm_context_get_usage(uint32_t session_id,
                          llm_type_t type,
                          cloud_provider_t provider,
                          const char *model,
                          llm_context_usage_t *usage) {
   if (!usage) {
      return 1;
   }

   memset(usage, 0, sizeof(*usage));

   /* Get context size for current provider */
   usage->max_tokens = llm_context_get_size(type, provider, model);

   /* Get last known prompt tokens for this session */
   pthread_mutex_lock(&s_state.mutex);
   session_token_tracking_t *tracking = get_session_tracking(session_id, false);
   if (tracking) {
      usage->current_tokens = tracking->last_prompt_tokens;
   }
   pthread_mutex_unlock(&s_state.mutex);

   /* Calculate percentage */
   if (usage->max_tokens > 0) {
      usage->usage_percent = (float)usage->current_tokens / (float)usage->max_tokens;
   }

   usage->needs_compaction = (usage->usage_percent >= llm_context_hard_threshold());

   return 0;
}

/* =============================================================================
 * Compaction Functions
 * ============================================================================= */

float llm_context_hard_threshold(void) {
   const float t = g_config.llm.compact_hard_threshold;
   return t > 0.0f && t <= 1.0f ? t : LLM_CONTEXT_HARD_THRESHOLD_DEFAULT;
}

void llm_context_note_request(uint32_t session_id,
                              int estimate,
                              llm_type_t type,
                              cloud_provider_t provider,
                              const char *model) {
   llm_model_key_t key; /* built unlocked: naming the default model takes a session lock */
   model_key(&key, type, provider, model);
   pthread_mutex_lock(&s_state.mutex);
   session_token_tracking_t *tracking = get_session_tracking(session_id, true);
   if (tracking) {
      tracking->pending_estimate = estimate > 0 ? estimate : 1;
      tracking->pending_model = key;
   }
   pthread_mutex_unlock(&s_state.mutex);
}

/* Caller holds s_state.mutex.  What session @p session_id's requests say about
 * @p key's reading. */
static void calibration_locked(uint32_t session_id,
                               const llm_model_key_t *key,
                               llm_compaction_calibration_t *out) {
   memset(out, 0, sizeof(*out));
   const session_token_tracking_t *tracking = get_session_tracking(session_id, false);
   out->factor = factor_locked(key);
   if (tracking && tracking->has_last) {
      out->known = true;
      out->last_prompt = tracking->last_prompt_tokens;
      out->last_estimate = tracking->last_estimate;
      out->last_factor = factor_locked(&tracking->last_model);
   } else if (tracking) {
      /* Measured, but never against an estimate: its count is all there is. */
      out->last_prompt = tracking->last_prompt_tokens;
   }
}

void llm_context_calibration(uint32_t session_id,
                             llm_type_t type,
                             cloud_provider_t provider,
                             const char *model,
                             llm_compaction_calibration_t *out) {
   llm_model_key_t key;
   model_key(&key, type, provider, model);
   pthread_mutex_lock(&s_state.mutex);
   calibration_locked(session_id, &key, out);
   pthread_mutex_unlock(&s_state.mutex);
}

int llm_context_request_tokens(uint32_t session_id,
                               int estimate,
                               llm_type_t type,
                               cloud_provider_t provider,
                               const char *model) {
   llm_compaction_calibration_t cal;
   llm_context_calibration(session_id, type, provider, model, &cal);
   if (!cal.known) {
      /* Nothing to scale by: the larger of the estimate and the last count. */
      return estimate > cal.last_prompt ? estimate : cal.last_prompt;
   }
   return llm_compaction_calibrated_tokens(&cal, estimate);
}

bool llm_context_over_threshold(uint32_t session_id,
                                struct json_object *history,
                                int extra_tokens,
                                llm_type_t type,
                                cloud_provider_t provider,
                                const char *model,
                                float threshold) {
   const int max_tokens = llm_context_get_size(type, provider, model);
   if (max_tokens <= 0) {
      return false;
   }
   if (threshold <= 0 || threshold > 1.0f) {
      threshold = llm_context_hard_threshold();
   }
   const int estimated = (history ? llm_context_estimate_tokens(history) : 0) + extra_tokens;
   const int tokens = llm_context_request_tokens(session_id, estimated, type, provider, model);
   const bool over = (float)tokens / (float)max_tokens >= threshold;
   if (over) {
      OLOG_INFO("llm_context: session %u reaches %.0f%% of its window: ~%d tokens (estimate %d), "
                "max=%d",
                session_id, threshold * 100.0f, tokens, estimated, max_tokens);
   }
   return over;
}

int llm_context_fit_reply(int max_tokens,
                          struct json_object *history,
                          const char *input_text,
                          struct json_object *tools,
                          llm_type_t type,
                          cloud_provider_t provider,
                          const char *model) {
   const int window = llm_context_get_size(type, provider, model);
   if (window <= 0 || max_tokens <= LLM_REPLY_ROOM_MIN) {
      return max_tokens;
   }
   const int estimate = llm_compaction_request_estimate(history, input_text);
   const int tool_tokens = tools ? (int)(strlen(json_object_to_json_string(tools)) / 4) : 0;
   /* Measured by its session only when it is that session's own conversation
    * request.  A side call (extraction, compaction, a briefing, a summarizer)
    * or a call with no session is its own estimate: never the local session's
    * (id 0) or another conversation's count. */
   const session_t *session = llm_cache_monitor_conversation_session();
   llm_compaction_calibration_t cal = { 0 };
   if (session) {
      llm_context_calibration(session->session_id, type, provider, model, &cal);
   }
   const int input = llm_compaction_reply_input(session ? &cal : NULL, estimate, tool_tokens);
   const int fitted = llm_compaction_reply_room(max_tokens, window, input);
   if (fitted < max_tokens) {
      OLOG_INFO("llm_context: reply ceiling %d -> %d (~%d input tokens of a %d window)", max_tokens,
                fitted, input, window);
   }
   return fitted;
}

void llm_context_note_compacted(uint32_t session_id, int estimate) {
   pthread_mutex_lock(&s_state.mutex);
   session_token_tracking_t *tracking = get_session_tracking(session_id, false);
   if (tracking) {
      /* The last response's count was of the history before the swap: it
       * becomes what the swapped history would read as, on the same model. */
      if (tracking->has_last) {
         llm_compaction_calibration_t cal;
         calibration_locked(session_id, &tracking->last_model, &cal);
         tracking->last_prompt_tokens = llm_compaction_calibrated_tokens(&cal, estimate);
         tracking->last_estimate = estimate;
      } else {
         tracking->last_prompt_tokens = estimate;
      }
      /* That count is worked out, not measured: no sample is taken against it. */
      tracking->has_base = false;
   }
   pthread_mutex_unlock(&s_state.mutex);
}

/* =============================================================================
 * Compaction Helpers (Phase 1 LCM — escalation levels)
 * ============================================================================= */

static bool build_compaction_config(llm_resolved_config_t *cfg) {
   if (g_config.llm.compact_use_session || !g_config.llm.compact_provider[0])
      return false;

   memset(cfg, 0, sizeof(*cfg));

   const char *p = g_config.llm.compact_provider;
   if (strcmp(p, "claude") == 0) {
      cfg->type = LLM_CLOUD;
      cfg->cloud_provider = CLOUD_PROVIDER_CLAUDE;
      cfg->endpoint = llm_cloud_url(CLOUD_PROVIDER_CLAUDE);
      cfg->api_key = g_secrets.claude_api_key;
   } else if (strcmp(p, "openai") == 0) {
      cfg->type = LLM_CLOUD;
      cfg->cloud_provider = CLOUD_PROVIDER_OPENAI;
      cfg->endpoint = llm_cloud_url(CLOUD_PROVIDER_OPENAI);
      cfg->api_key = g_secrets.openai_api_key;
   } else if (strcmp(p, "gemini") == 0) {
      cfg->type = LLM_CLOUD;
      cfg->cloud_provider = CLOUD_PROVIDER_GEMINI;
      cfg->endpoint = llm_cloud_url(CLOUD_PROVIDER_GEMINI);
      cfg->api_key = g_secrets.gemini_api_key;
   } else if (strcmp(p, "openrouter") == 0) {
      cfg->type = LLM_CLOUD;
      cfg->cloud_provider = CLOUD_PROVIDER_OPENROUTER;
      cfg->endpoint = llm_cloud_url(CLOUD_PROVIDER_OPENROUTER);
      cfg->api_key = g_secrets.openrouter_api_key;
   } else if (strcmp(p, "local") == 0) {
      cfg->type = LLM_LOCAL;
      cfg->cloud_provider = CLOUD_PROVIDER_NONE;
      cfg->endpoint = g_config.llm.local.endpoint;
   } else {
      return false;
   }

   /* compact_model is a provider-native name, or a "vendor/model" slug when
    * compact_provider is "openrouter"; an empty value under OpenRouter uses the main
    * OpenRouter default. */
   cfg->model = g_config.llm.compact_model[0] ? g_config.llm.compact_model : NULL;
   if (cfg->cloud_provider == CLOUD_PROVIDER_OPENROUTER && !cfg->model)
      cfg->model = llm_get_default_openrouter_model();
   cfg->suppress_tools = true;
   safe_strscpy(cfg->thinking_mode, "disabled");
   cfg->timeout_ms = g_config.network.summarization_timeout_ms;

   if (cfg->type == LLM_CLOUD && (!cfg->api_key || !cfg->api_key[0])) {
      OLOG_WARNING("llm_context: Dedicated compaction provider '%s' has no API key, "
                   "falling back to session provider",
                   p);
      return false;
   }

   return true;
}

/* Who summarizes: @p config's model, or the dedicated compaction provider when
 * one is set and @p own_model is false. */
typedef struct {
   const session_llm_config_t *config;
   bool own_model;
   const llm_compaction_calibration_t *cal; /* the conversation's, or NULL */
} summarizer_t;

static char *compact_with_llm(struct json_object *to_summarize,
                              llm_compaction_level_t level,
                              int words,
                              const summarizer_t *who) {
   const session_llm_config_t *config = who->config;
   /* The summarizer never sees reasoning a vendor issued for itself: with no
    * stripped copy there is no summary. */
   struct json_object *clean = llm_history_strip_internal(to_summarize);
   if (!clean) {
      OLOG_ERROR("llm_context: out of memory preparing the summary input; not summarizing");
      return NULL;
   }
   /* Persisted tool-captured images (see llm_tools_add_results_openai/claude)
    * would otherwise get JSON-serialized whole below — hundreds of KB of
    * base64 shipped as literal prompt text to the summarizer for zero
    * summarization value. */
   struct json_object *no_vision = llm_history_strip_vision_content(clean);
   json_object_put(clean);
   if (!no_vision) {
      OLOG_ERROR("llm_context: out of memory leaving images out of the summary input");
      return NULL;
   }
   clean = no_vision;
   const char *json_str = json_object_to_json_string(clean);
   size_t json_len = strlen(json_str);

   /* The conversation is fenced by a delimiter made for this call: a fixed one
    * is public, and any tool result or web page could carry it to end the fence
    * early and speak as the prompt. */
   unsigned char nonce_bytes[8];
   char nonce[2 * sizeof(nonce_bytes) + 1];
   if (getrandom(nonce_bytes, sizeof(nonce_bytes), 0) != (ssize_t)sizeof(nonce_bytes)) {
      OLOG_ERROR("llm_context: no random delimiter for the summary input; not summarizing");
      json_object_put(clean);
      return NULL;
   }
   for (size_t i = 0; i < sizeof(nonce_bytes); i++) {
      snprintf(nonce + 2 * i, 3, "%02x", nonce_bytes[i]);
   }
   /* A normal summary in the words the core gave it; an aggressive one is five
    * bullets whatever the input. */
   char prefix[sizeof(COMPACTION_PROMPT_L1) + 16];
   if (level == LLM_COMPACT_AGGRESSIVE) {
      safe_strscpy(prefix, COMPACTION_PROMPT_L2);
   } else {
      snprintf(prefix, sizeof(prefix), COMPACTION_PROMPT_L1, words);
   }
   const size_t prompt_len = strlen(prefix) + json_len + 2 * (sizeof(nonce) + 40) + 1;
   char *prompt = malloc(prompt_len);
   if (!prompt) {
      json_object_put(clean);
      return NULL;
   }
   snprintf(prompt, prompt_len, "%s---BEGIN-CONVERSATION-%s---\n%s\n---END-CONVERSATION-%s---",
            prefix, nonce, json_str, nonce);
   json_object_put(clean);

   struct json_object *request = json_object_new_array();
   struct json_object *user_msg = json_object_new_object();
   json_object_object_add(user_msg, "role", json_object_new_string("user"));
   json_object_object_add(user_msg, "content", json_object_new_string(prompt));
   json_object_array_add(request, user_msg);
   free(prompt);

   llm_tools_suppress_push();

   /* The dedicated compaction provider when one is set, else the summarizer's
    * own model (the session's, or the one it switched from); tools off, no
    * thinking, the summary timeout. */
   llm_resolved_config_t compact_cfg;
   bool dedicated = !who->own_model && build_compaction_config(&compact_cfg);
   if (dedicated && compact_cfg.type == LLM_CLOUD) {
      /* A range the compaction model can't hold would fail every LLM level and
       * fall to the mechanical summary: the conversation's model holds it.  A
       * cloud model's window is a table lookup; a local one's would ask its
       * server and replace the window the local chat model is planned by. */
      const int window = llm_context_get_size(compact_cfg.type, compact_cfg.cloud_provider,
                                              compact_cfg.model);
      /* The request at the conversation's measured density (no system prompt
       * or tools around it); unmeasured, as after a restart, at the densest. */
      const float read = (float)prompt_len / 4.0f * llm_compaction_density(who->cal);
      const int need = read >= (float)INT_MAX ? INT_MAX : (int)read;
      if (!llm_compaction_fits_window(need, window)) {
         OLOG_INFO("llm_context: the summary input (~%d tokens) doesn't fit the compaction "
                   "model's window (%d); summarizing with the conversation's model",
                   need, window);
         dedicated = false;
      }
   }
   if (!dedicated) {
      if (!config || llm_resolve_config(config, &compact_cfg) != 0) {
         OLOG_ERROR("llm_context: no model to summarize with");
         llm_tools_suppress_pop();
         json_object_put(request);
         return NULL;
      }
      compact_cfg.suppress_tools = true;
      safe_strscpy(compact_cfg.thinking_mode, "disabled");
      compact_cfg.timeout_ms = g_config.network.summarization_timeout_ms;
   } else {
      OLOG_INFO("llm_context: Using dedicated compaction provider: %s %s",
                g_config.llm.compact_provider,
                compact_cfg.model ? compact_cfg.model : "(default model)");
   }
   /* On no session's behalf: a session's call would read its cancel, stash its
    * reasoning as the session's answer and look for a compaction of its own,
    * while the session's next turn runs. */
   session_t *outer = session_get_command_context();
   session_set_command_context(NULL);
   const int kind_prev = llm_cache_monitor_push_kind(LLM_CALL_COMPACTION);
   char *summary = llm_chat_completion_with_config(request, NULL, &compact_cfg);
   session_set_command_context(outer);
   llm_cache_monitor_pop_kind(kind_prev);

   llm_tools_suppress_pop();
   json_object_put(request);

   return summary;
}

/* The summarizer's call (llm_compaction_summarize_fn); @p ctx is a summarizer_t. */
static char *compact_with_llm_cb(struct json_object *to_summarize,
                                 llm_compaction_level_t level,
                                 int words,
                                 void *ctx) {
   return compact_with_llm(to_summarize, level, words, ctx);
}

static char *summarize_with(struct json_object *to_summarize,
                            int kept_tokens,
                            int window_tokens,
                            const llm_compaction_calibration_t *cal,
                            const char *tag,
                            const summarizer_t *who,
                            const atomic_bool *cancel,
                            llm_compaction_level_t *level_out) {
   int window = window_tokens;
   llm_resolved_config_t resolved;
   if (window <= 0 && who->config && llm_resolve_config(who->config, &resolved) == 0) {
      window = llm_context_get_size(resolved.type, resolved.cloud_provider, resolved.model);
   }
   /* The target in the history estimate's units: what the model's window has
    * room for once the fixed part is in, at its density. */
   const int target_tokens = llm_compaction_estimate_budget(
       cal, llm_compaction_target_tokens(window, llm_context_hard_threshold()));
   return llm_compaction_summarize(to_summarize, kept_tokens, target_tokens, tag,
                                   compact_with_llm_cb, (void *)who, cancel, level_out);
}

char *llm_context_summarize(struct json_object *to_summarize,
                            int kept_tokens,
                            int window_tokens,
                            const llm_compaction_calibration_t *cal,
                            const char *tag,
                            const session_llm_config_t *config,
                            const atomic_bool *cancel,
                            llm_compaction_level_t *level_out) {
   /* The conversation's calibration: whether the compaction model's window
    * holds the range (llm_compaction.h). */
   const summarizer_t who = { .config = config, .own_model = false, .cal = cal };
   return summarize_with(to_summarize, kept_tokens, window_tokens, cal, tag, &who, cancel,
                         level_out);
}

char *llm_context_resummarize(struct json_object *to_summarize,
                              const char *tag,
                              const session_llm_config_t *config,
                              const atomic_bool *cancel,
                              llm_compaction_level_t *level_out) {
   const summarizer_t who = { .config = config, .own_model = true, .cal = NULL };
   return summarize_with(to_summarize, 0, 0, NULL, tag, &who, cancel, level_out);
}

/* =============================================================================
 * Utility Functions
 * ============================================================================= */

char *llm_context_usage_string(const llm_context_usage_t *usage, char *buf, size_t buf_len) {
   if (!usage || !buf || buf_len == 0) {
      return buf;
   }

   snprintf(buf, buf_len, "%d/%d (%.0f%%)", usage->current_tokens, usage->max_tokens,
            usage->usage_percent * 100.0f);

   return buf;
}
