#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "hw/core/machine.h"
#include "exec/target.h"
#include <stdarg.h>

const char* interp_cpu_default_model(const MachineClass* mc) {
    if (mc && mc->default_cpu_type) {
        return mc->default_cpu_type;
    }
    return interp_target.default_model;
}

bool interp_cpu_has_models(void) {
    return interp_target.models != NULL;
}

const InterpCPUModel* interp_cpu_find_model(const char* name, size_t len) {
    for (const InterpCPUModel* model = interp_target.models; model && model->name; model++) {
        if (strlen(model->name) == len && !memcmp(model->name, name, len)) {
            return model;
        }
    }
    return NULL;
}

typedef struct InterpCPUHelpFeature {
    char* name;
    bool baseline;
    bool in_level;
    bool enabled;
    bool configurable;
} InterpCPUHelpFeature;

typedef struct InterpCPULimit {
    const char* category;
    const char* description;
} InterpCPULimit;

struct InterpCPUReport {
    InterpCPULimit* limits;
    size_t limit_count;
    FILE* out;
    const char* level;
    InterpCPUHelpFeature* features;
    size_t count;
    size_t next;
    bool live;
    bool deterministic;
    bool collect_baseline;
    bool print_properties;
    bool have_properties;
    bool failed;
};

static void report_feature(InterpCPUReport* report, const char* name,
                           bool enabled, bool configurable, bool in_level) {
    if (!report) {
        return;
    }
    if (report->live) {
        if (enabled) {
            fprintf(report->out, " %s", name);
        }
        return;
    }
    if (report->print_properties || report->failed) {
        return;
    }
    if (report->collect_baseline) {
        InterpCPUHelpFeature* features = realloc(report->features,
                                                 (report->count + 1) * sizeof(*features));
        if (!features) {
            report->failed = true;
            return;
        }
        report->features = features;
        char* copy = strdup(name);
        if (!copy) {
            report->failed = true;
            return;
        }
        report->features[report->count++] = (InterpCPUHelpFeature){
            .name = copy,
            .baseline = enabled,
            .enabled = enabled,
            .configurable = configurable,
        };
        return;
    }
    assert(report->next < report->count);
    InterpCPUHelpFeature* feature = &report->features[report->next++];
    assert(!strcmp(name, feature->name));
    feature->enabled = enabled;
    feature->in_level = in_level;
    feature->configurable |= configurable;
}

void interp_cpu_report_feature(InterpCPUReport* report, const char* name,
                               bool enabled, bool configurable) {
    report_feature(report, name, enabled, configurable, false);
}

void interp_cpu_report_level(InterpCPUReport* report, const char* name) {
    if (report) {
        report->level = name;
    }
}

void interp_cpu_report_isa_feature(InterpCPUReport* report, const char* name,
                                   bool enabled, bool in_level) {
    report_feature(report, name, enabled, false, in_level);
}

void interp_cpu_report_property(InterpCPUReport* report, const char* name) {
    if (report && report->print_properties) {
        if (!report->have_properties) {
            fputs("\nProperties:\n", report->out);
            report->have_properties = true;
        }
        fprintf(report->out, "  %s=VALUE\n", name);
    }
}

static bool report_cpu_model(InterpCPUReport* report, const InterpCPUModel* model) {
#ifdef CONFIG_USER_ONLY
    CPUState* cpu = interp_cpu_create(NULL);
#else
    MachineState machine = {.mode = MACHINE_MODE_SYSTEM, .icount.enabled = report->deterministic};
    CPUState* cpu = interp_cpu_create(&machine);
#endif
    if (!cpu) {
        return false;
    }
#ifdef CONFIG_USER_ONLY
    cpu->runtime.user.icount.enabled = report->deterministic;
#endif
    bool configured = interp_cpu_configure(cpu, model->name);
    if (configured) {
        report->next = 0;
        report->level = NULL;
        interp_target.report_cpu(cpu, report);
        assert(report->collect_baseline || report->print_properties || report->failed ||
               report->next == report->count);
    }
#ifdef CONFIG_USER_ONLY
    interp_cpu_destroy(cpu);
#else
    machine_destroy(&machine);
#endif
    return configured && !report->failed;
}

/* Share repeated limitations across models, keeping the catalog readable. */
static void print_limit_ref(InterpCPUReport* report, const char* category, const char* text) {
    if (!text) {
        return;
    }
    size_t i = 0;
    while (i < report->limit_count &&
           (strcmp(category, report->limits[i].category) ||
            strcmp(text, report->limits[i].description))) {
        i++;
    }
    if (i == report->limit_count) {
        report->limits[report->limit_count++] = (InterpCPULimit){category, text};
    }
    fprintf(report->out, " [%zu]", i + 1);
}

static void print_model_help(InterpCPUReport* report, const InterpCPUModel* model) {
    FILE* out = report->out;
    fprintf(out, "  %s", model->name);
    print_limit_ref(report, "System", model->system_limit);
    print_limit_ref(report, "Security", model->security_limit);
    fprintf(out, "\n    %s\n", model->description);
    if (report->level) {
        fprintf(out, "    ISA level: %s\n", report->level);
    }
    fputs("    Extra extensions:", out);
    bool extra = false;
    for (size_t i = 0; i < report->count; i++) {
        const InterpCPUHelpFeature* feature = &report->features[i];
        if (feature->enabled && !feature->baseline && !(report->level && feature->in_level)) {
            fprintf(out, " %s", feature->name);
            extra = true;
        }
    }
    fputs(extra ? "\n" : " none\n", out);

    bool removed = false;
    for (size_t i = 0; i < report->count; i++) {
        const InterpCPUHelpFeature* feature = &report->features[i];
        if (feature->baseline && !feature->enabled) {
            fprintf(out, "%s %s", removed ? "" : "    Disabled baseline extensions:",
                    feature->name);
            removed = true;
        }
    }
    if (removed) {
        fputc('\n', out);
    }
}

InterpHWCaps interp_cpu_features(const CPUState* cpu, FILE* out) {
    if (!out) {
        return interp_target.report_cpu(cpu, NULL);
    }
    InterpCPUReport report = {.out = out, .live = true};
    fputs("Features:", out);
    InterpHWCaps caps = interp_target.report_cpu(cpu, &report);
    fputc('\n', out);
    if (report.level) {
        fprintf(out, "ISA level: %s\n", report.level);
    }
    return caps;
}

bool interp_cpu_print_help(FILE* out, bool deterministic, const char* default_model) {
    const InterpCPUModel* baseline = interp_target.models;
    InterpCPUReport report = {
        .out = out,
        .collect_baseline = true,
        .deterministic = deterministic,
    };
    size_t count = 0;
    while (baseline[count].name) {
        count++;
    }
    report.limits = calloc(2 * count, sizeof(*report.limits));
    bool ok = report.limits && report_cpu_model(&report, baseline);
    if (ok) {
        fprintf(out, "Available CPUs:\nDefault CPU: %s\nExtra extensions are relative to the listed ISA level or %s.\n\n",
                default_model, baseline->name);
        print_model_help(&report, baseline);
        report.collect_baseline = false;
    }
    for (const InterpCPUModel* model = baseline + 1; ok && model->name; model++) {
        ok = report_cpu_model(&report, model);
        if (ok) {
            print_model_help(&report, model);
        }
    }
    if (ok) {
        if (report.limit_count) {
            fputs("\nLimitations:\n", out);
            for (size_t i = 0; i < report.limit_count; i++) {
                const InterpCPULimit* limit = &report.limits[i];
                fprintf(out, "  [%zu] %s: %s\n", i + 1, limit->category, limit->description);
            }
        }
        fprintf(out, "\nBaseline extensions (%s):", baseline->name);
        for (size_t i = 0; i < report.count; i++) {
            if (report.features[i].baseline) {
                fprintf(out, " %s", report.features[i].name);
            }
        }
        fputs("\n\nExtensions:\n", out);
        for (size_t i = 0; i < report.count; i++) {
            fprintf(out, "  %s%s\n", report.features[i].name,
                    report.features[i].configurable ? " (+/-)" : "");
        }
        if (interp_target.set_feature) {
            fputs("\n(+/-) Enable with -cpu MODEL,+NAME or disable with -cpu MODEL,-NAME.\n"
                  "      -cpu MODEL,NAME=on|off also works. Overrides depend on the model.\n",
                  out);
        }
        report.print_properties = true;
        ok = ok && report_cpu_model(&report, baseline);
    }
    for (size_t i = 0; i < report.count; i++) {
        free(report.features[i].name);
    }
    free(report.limits);
    free(report.features);
    if (!ok) {
        fputs("aemu: cannot build CPU help\n", stderr);
    }
    return ok;
}

bool interp_cpu_error(InterpCPUError* error, const char* fmt, ...) {
    if (error && error->message && error->size) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(error->message, error->size, fmt, ap);
        va_end(ap);
    }
    return false;
}

static bool apply_cpu_option(CPUState* cpu, const char* option, InterpCPUError* error) {
    size_t len = strcspn(option, ",");
    bool accepts_overrides = interp_target.set_feature || interp_target.set_property;
    /* An unnamed override such as -cpu ,+feature also starts from the default. */
    const MachineState* machine = cpu->runtime.machine;
    const MachineClass* mc = machine ? machine->mc : NULL;
    const char* name = len ? option : interp_cpu_default_model(mc);
    size_t name_len = len ? len : strlen(name);
    const InterpCPUModel* model = interp_cpu_find_model(name, name_len);
    if (!model) {
        return interp_cpu_error(error, "unknown %s CPU '%.*s'", interp_target.name,
                                (int)name_len, name);
    }
    cpu->model_name = model->name;
    if (model->init) {
        model->init(cpu);
    }
    if (option[len] && !accepts_overrides) {
        return interp_cpu_error(error, "%s does not accept feature overrides", cpu->model_name);
    }
    for (const char* override = option + len; *override; override += len) {
        override++;
        len = strcspn(override, ",");
        char* argument = strndup(override, len);
        if (!argument) {
            return interp_cpu_error(error, "CPU options: %s", strerror(errno));
        }
        char* equals = strchr(argument, '=');
        bool ok;
        if (len > 1 && (*argument == '+' || *argument == '-') && !equals &&
            interp_target.set_feature) {
            ok = interp_target.set_feature(cpu, argument + 1, *argument == '+', error);
        } else if (equals && equals != argument && interp_target.set_feature &&
                   (!strcmp(equals + 1, "on") || !strcmp(equals + 1, "off"))) {
            *equals = 0;
            ok = interp_target.set_feature(cpu, argument, !strcmp(equals + 1, "on"), error);
        } else if (equals && equals != argument && equals[1] && interp_target.set_property) {
            *equals = '\0';
            ok = interp_target.set_property(cpu, argument, equals + 1, error);
        } else {
            ok = interp_cpu_error(error, "invalid CPU feature '%s'", argument);
        }
        free(argument);
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool interp_cpu_apply(CPUState* cpu, const char* option, InterpCPUError* error) {
    if (!apply_cpu_option(cpu, option ? option : "", error)) {
        return false;
    }
    if (!interp_cpu_config_valid(cpu)) {
        return interp_cpu_error(error, "inconsistent %s CPU configuration", interp_target.name);
    }
    return true;
}

bool interp_cpu_configure(CPUState* cpu, const char* option) {
    char message[256];
    InterpCPUError error = {message, sizeof(message)};
    if (!interp_cpu_apply(cpu, option, &error)) {
        fprintf(stderr, "aemu: %s\n", message);
        return false;
    }
    return true;
}
