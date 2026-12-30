/** @file
 * @brief Simple bflat build test
 *
 * Test that compiles a C# source file using bflat inside a Docker container.
 *
 * Copyright (C) 2025-2026 Demerzel Solutions Limited (Nethermind)
 *
 * @author Maksim Menshikov <maksim.menshikov@nethermind.io>
 */

/** @page bflat_ts_build Build a C# program with bflat
 *
 * @objective Verify that bflat can successfully compile a C# source file
 *            targeting a given architecture/libc inside the specified bflat
 *            Docker image.
 *
 * @param ta            Test Agent name (must have Docker available)
 * @param cs_file       C# source filename (resolved from the @c cs/ subdir
 *                      next to the test binary)
 * @param bflat_image   Docker image providing the bflat compiler.  Use @c -
 *                      (or omit) to pick up the image of @p bflat_arch in the
 *                      @c TS_BFLAT_IMAGE environment variable, falling back
 *                      to the pinned one (see tsapi_bflat_resolve_image()).
 * @param bflat_arch    Target architecture passed to @c --arch
 * @param bflat_libc    Target libc passed to @c --libc
 * @param run             If @c TRUE, run the compiled binary after a successful
 *                        build: under qemu for @c musl, inside the Zisk
 *                        container for @c zisk / @c zisk_sim, on the Airbender
 *                        simulator for @c airbender
 * @param run_timeout_ms  Timeout in milliseconds for the run step; must be
 *                        large enough to accommodate a Docker image pull on
 *                        first use
 * @param qemu_path       Path to qemu-riscv64-static on the agent, or empty
 *                        to use the default (#TSAPI_QEMU_DEFAULT_PATH)
 * @param zkvm_image      SP1/OpenVM harness image or Airbender runner image,
 *                        or @c - for the pinned default: built from
 *                        bflat-sp1 / bflat-openvm, or
 *                        #TSAPI_AIRBENDER_DEFAULT_IMAGE
 * @param openvm_config   openvm.toml filename next to the binary, for a
 *                        harness image that takes one, or @c - to use the
 *                        extension set built into the harness
 * @param zisk_image      Zisk Docker image to use when running @c zisk /
 *                        @c zisk_sim binaries, or empty for
 *                        #TSAPI_ZISK_DEFAULT_IMAGE
 * @param bflat_extlib    Path passed to @c --extlib (e.g. path to
 *                        @c libziskos.bflat.manifest inside the container, or
 *                        the URL of a .nupkg), or empty to omit the flag.
 *                        @c <url>.tar.gz#<manifest> names a release archive
 *                        (such as the libairbender one of bflat-airbender):
 *                        the agent downloads and unpacks it next to the
 *                        source, and bflat gets its @c <manifest>.
 *                        @c TS_BFLAT_EXTLIB overrides it per platform (see
 *                        tsapi_bflat_resolve_extlib()), and
 *                        @c TS_BFLAT_CODEGENOPT adds @c --codegenopt values
 *                        (see tsapi_bflat_env_codegenopt())
 * @param zisk_ta         Test agent to run the Zisk container on; if omitted
 *                        (or equal to @p ta) the same agent is used
 * @param bflat_define    Optional C# preprocessor symbol passed as @c -d:SYMBOL
 *                        (e.g. @c FIXED); omit to compile without any define
 * @param bflat_codegenopt  Optional @c --codegenopt values of the test itself
 *                        (@c name=value, several separated by semicolons), given
 *                        before those of @c TS_BFLAT_CODEGENOPT; omit for none
 * @param unwind_split_min  Optional. The unwind info of every binary is
 *                        checked against its code with @c eh_frame_check.py
 *                        before it is run; this requires at least this many
 *                        frames over 2040 bytes that are allocated in two
 *                        steps with the CFA on SP. Omit to only check (the
 *                        same as 0); -1 skips the check, which is the
 *                        default with @p remove_eh, as there are no unwind
 *                        tables then. The agent needs Python 3
 *
 * @par Scenario:
 *
 */

#ifndef TE_TEST_NAME
#define TE_TEST_NAME "build"
#endif

#include "te_config.h"
#include "tapi_test.h"
#include "tapi_job.h"
#include "tapi_file.h"
#include "te_file.h"
#include "te_string.h"
#include "rcf_rpc.h"
#include "tapi_rpc_unistd.h"
#include "tapi_rpc_stdio.h"
#include "tapi_rpc_signal.h"
#include "ts_container.h"
#include "tsapi_airbender.h"
#include "tsapi_bflat.h"
#include "tsapi_qemu.h"
#include "tsapi_zisk.h"
#include "tsapi_zkvm.h"

#include <time.h>
#include <unistd.h>
#include <limits.h>

/** Path inside the container where sources are mounted */
#define CONTAINER_SRC_DIR  "/src"

/* The SP1 and OpenVM harnesses take an input path positionally; these programs
 * read nothing, so the test drops an empty file next to the binary. */
#define ZKVM_EMPTY_INPUT   "zkvm_empty.bin"

/* The Airbender simulator takes its input as hex words; this one is empty. */
#define AIRBENDER_EMPTY_INPUT  "airbender_empty.hex"

/* Where a release archive named by bflat_extlib is unpacked, under the
 * source directory and so in the bflat container too. */
#define EXTLIB_DIR  "extlib"

/* Separates a release archive from the manifest in it in bflat_extlib. */
#define EXTLIB_ARCHIVE_SUFFIX  ".tar.gz#"

/**
 * Download of the extlib archive: GitHub can take well over the default
 * 10 s RPC timeout to serve a release asset, and drops a connection now and
 * then. curl makes up to 4 attempts of at most 12 s each, 2 s apart (54 s at
 * worst), so it ends before the RPC wait gives up.
 */
#define EXTLIB_DOWNLOAD_TIMEOUT_MS  (60 * 1000)
#define EXTLIB_CURL_RETRY  "--retry 3 --retry-all-errors --retry-delay 2 " \
                           "--max-time 12"

/** Build timeout: 5 minutes should be enough even on a slow machine */
#define BUILD_TIMEOUT_MS  (5 * 60 * 1000)

/** Default run timeout: 10 minutes, covers Docker image pull on first use */
#define RUN_TIMEOUT_MS_DEFAULT  (10 * 60 * 1000)

int
main(int argc, char **argv)
{
    const char         *ta;
    const char         *cs_file;
    const char         *bflat_image;
    const char         *bflat_arch;
    const char         *bflat_libc;
    const char         *bflat_stdlib;
    bool                verbose;
    bool                no_globalization;
    bool                no_stacktrace_data;
    bool                no_pthread;
    bool                no_pie;
    bool                run;
    int                 run_timeout_ms;
    const char         *qemu_path;
    const char         *zisk_image;
    const char         *zkvm_image;
    const char         *openvm_config;
    const char         *bflat_extlib;
    const char         *bflat_define      = NULL;
    const char         *bflat_codegenopt  = NULL;
    const char         *codegenopt[TSAPI_BFLAT_CODEGENOPT_MAX];
    unsigned int        codegenopt_n      = 0;

    rcf_rpc_server     *rpcs              = NULL;
    char               *test_dir          = NULL;
    char               *src_dir           = NULL;
    ts_container        container         = TS_CONTAINER_INIT;
    ts_container_params_docker dp         = TS_CONTAINER_PARAMS_DOCKER;
    tapi_job_t         *job               = NULL;
    tapi_job_t         *run_job           = NULL;
    tapi_job_channel_t *out_channels[2];
    tapi_job_channel_t *run_channels[2];
    tapi_job_status_t   status;
    tapi_job_status_t   run_status;
    bool                container_created = false;
    tsapi_qemu_runner   qemu              = TSAPI_QEMU_RUNNER_INIT;
    bool                qemu_created      = false;
    tsapi_zisk_runner   zisk              = TSAPI_ZISK_RUNNER_INIT;
    bool                zisk_created      = false;
    tsapi_zkvm_runner   zkvm              = TSAPI_ZKVM_RUNNER_INIT;
    bool                zkvm_created      = false;
    tsapi_zkvm_target   zkvm_target       = TSAPI_ZKVM_TARGET_SP1;
    tsapi_airbender_runner airbender      = TSAPI_AIRBENDER_RUNNER_INIT;
    bool                airbender_created = false;
    bool                airbender_run     = false;
    te_string           extlib_path       = TE_STRING_INIT;
    const char         *zisk_ta           = NULL;
    rcf_rpc_server     *zisk_rpcs         = NULL;
    char               *zisk_src_dir      = NULL;
    bool                zisk_src_created  = false;

    te_string           local_cs_path     = TE_STRING_INIT;
    te_string           remote_cs_path    = TE_STRING_INIT;
    te_string           remote_out        = TE_STRING_INIT;
    te_string           agent_binary_path = TE_STRING_INIT;

    const char         *expected_stdout   = NULL;
    te_bool             remove_eh         = FALSE;
    int                 expected_status   = 0;
    int                 unwind_split_min  = 0;
    tapi_job_channel_t *stdout_filter     = NULL;
    tapi_job_buffer_t   stdout_buf        = TAPI_JOB_BUFFER_INIT;

    struct timespec     t_build_start, t_build_end;
    long long           build_elapsed_ms  = -1;
    struct timespec     t_run_start, t_run_end;
    long long           run_elapsed_ms    = -1;

    TEST_START;
    TEST_GET_STRING_PARAM(ta);
    TEST_GET_STRING_PARAM(cs_file);
    TEST_GET_OPT_STRING_PARAM(bflat_image);
    TEST_GET_STRING_PARAM(bflat_arch);
    bflat_image = tsapi_bflat_resolve_image(bflat_image, bflat_arch);
    TEST_GET_STRING_PARAM(bflat_libc);
    TEST_GET_OPT_STRING_PARAM(bflat_stdlib);
    TEST_GET_BOOL_PARAM(verbose);
    TEST_GET_BOOL_PARAM(no_globalization);
    TEST_GET_BOOL_PARAM(no_stacktrace_data);
    TEST_GET_BOOL_PARAM(no_pthread);
    TEST_GET_BOOL_PARAM(no_pie);
    TEST_GET_BOOL_PARAM(run);
    TEST_GET_INT_PARAM(run_timeout_ms);
    TEST_GET_OPT_STRING_PARAM(qemu_path);
    TEST_GET_OPT_STRING_PARAM(zisk_image);
    TEST_GET_OPT_STRING_PARAM(zkvm_image);
    TEST_GET_OPT_STRING_PARAM(openvm_config);
    /* "-" is how a package says "no opinion"; the runner takes NULL for that. */
    if (zkvm_image != NULL && strcmp(zkvm_image, "-") == 0)
        zkvm_image = NULL;
    TEST_GET_OPT_STRING_PARAM(bflat_extlib);
    CHECK_RC(tsapi_bflat_resolve_extlib(bflat_extlib, bflat_libc,
                                        &bflat_extlib));
    CHECK_RC(tsapi_bflat_env_codegenopt(codegenopt, &codegenopt_n));
    if (TEST_HAS_PARAM(bflat_define))
        TEST_GET_OPT_STRING_PARAM(bflat_define);
    if (TEST_HAS_PARAM(bflat_codegenopt))
        TEST_GET_OPT_STRING_PARAM(bflat_codegenopt);
    TEST_GET_OPT_STRING_PARAM(expected_stdout);
    /* Same "-" convention as the image parameters above: no opinion. */
    if (expected_stdout != NULL && strcmp(expected_stdout, "-") == 0)
        expected_stdout = NULL;
    /*
     * Exception handling is a build-time policy, and the two settings behave
     * differently enough that a test has to say which one it means: with the
     * unwind tables the runtime dispatches a throw in two passes and a guest
     * can catch it, and without them RhpThrowEx is diverted to the guest's
     * own ZkvmThrow. Packages that do not care leave both alone.
     */
    if (TEST_HAS_PARAM(remove_eh))
        TEST_GET_BOOL_PARAM(remove_eh);
    if (TEST_HAS_PARAM(expected_status))
        TEST_GET_INT_PARAM(expected_status);
    /*
     * The unwind info of every binary is checked against its code
     * (eh_frame_check.py of the suite): a compiler that describes a frame
     * wrongly breaks only the programs that throw through that frame, and
     * a test that does not throw there would pass. The parameter says how
     * many frames that are allocated in two steps with the CFA on SP the
     * binary must have: a test of such frames must not pass because there
     * are none.
     */
    if (remove_eh)
        unwind_split_min = -1;
    if (TEST_HAS_PARAM(unwind_split_min))
        TEST_GET_INT_PARAM(unwind_split_min);
    TEST_GET_TA(zisk, zisk_ta);

    TEST_STEP("Resolve local path to '%s'", cs_file);
    {
        char exe_buf[PATH_MAX];
        ssize_t exe_len;

        exe_len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
        if (exe_len > 0)
        {
            exe_buf[exe_len] = '\0';
            test_dir = te_dirname(exe_buf);
        }
        else
        {
            WARN("readlink(/proc/self/exe) failed, falling back to argv[0]");
            test_dir = te_dirname(argv[0]);
        }
    }
    if (test_dir == NULL)
        TEST_FAIL("Failed to determine test binary directory");

    te_string_append(&local_cs_path, "%s/cs/%s", test_dir, cs_file);
    te_string_append(&remote_cs_path,
                              CONTAINER_SRC_DIR "/%s", cs_file);
    te_string_append(&remote_out,
                              CONTAINER_SRC_DIR "/%.*s",
                              (int)(strrchr(cs_file, '.') != NULL
                                    ? strrchr(cs_file, '.') - cs_file
                                    : (int)strlen(cs_file)),
                              cs_file);

    TEST_STEP("Create RPC server on agent '%s'", ta);
    CHECK_RC(rcf_rpc_server_create(ta, "rpcs_build", &rpcs));

    TEST_STEP("Create temporary source directory on the agent");
    src_dir = tapi_file_make_custom_pathname(NULL, "/tmp", NULL);
    if (src_dir == NULL)
        TEST_FAIL("Failed to generate temporary directory name");

    RPC_AWAIT_ERROR(rpcs);
    if (rpc_mkdir(rpcs, src_dir, RPC_S_IRWXU) != 0)
        TEST_FAIL("Failed to create temporary directory '%s'", src_dir);

    TEST_STEP("Copy '%s' to agent '%s:%s'",
              local_cs_path.ptr, ta, src_dir);
    {
        te_string agent_cs_path = TE_STRING_INIT;

        te_string_append(&agent_cs_path, "%s/%s", src_dir, cs_file);
        CHECK_RC(tapi_file_copy_ta(NULL, local_cs_path.ptr,
                                   ta, agent_cs_path.ptr));
        te_string_free(&agent_cs_path);
    }

    if (bflat_extlib != NULL &&
        strstr(bflat_extlib, EXTLIB_ARCHIVE_SUFFIX) != NULL)
    {
        const char *manifest = strstr(bflat_extlib, EXTLIB_ARCHIVE_SUFFIX) +
                               strlen(EXTLIB_ARCHIVE_SUFFIX);
        int         url_len  = (int)(manifest - bflat_extlib) - 1;
        tarpc_pid_t pid;
        rpc_wait_status st;

        TEST_STEP("Download and unpack '%.*s' on the agent",
                  url_len, bflat_extlib);
        RPC_AWAIT_ERROR(rpcs);
        pid = rpc_te_shell_cmd(rpcs,
                               "mkdir -p %s/" EXTLIB_DIR " && "
                               "curl -fsSL " EXTLIB_CURL_RETRY " "
                               "-o %s/extlib.tar.gz '%.*s' && "
                               "tar -xzf %s/extlib.tar.gz -C %s/" EXTLIB_DIR,
                               -1, NULL, NULL, NULL,
                               src_dir, src_dir, url_len, bflat_extlib,
                               src_dir, src_dir);
        if (pid <= 0)
            TEST_FAIL("Failed to start the download of '%.*s'",
                      url_len, bflat_extlib);
        RPC_AWAIT_ERROR(rpcs);
        rpcs->timeout = EXTLIB_DOWNLOAD_TIMEOUT_MS;
        if (rpc_waitpid(rpcs, pid, &st, 0) != pid ||
            st.flag != RPC_WAIT_STATUS_EXITED || st.value != 0)
            TEST_FAIL("Failed to download and unpack '%.*s'",
                      url_len, bflat_extlib);

        te_string_append(&extlib_path, CONTAINER_SRC_DIR "/" EXTLIB_DIR "/%s",
                         manifest);
        bflat_extlib = extlib_path.ptr;
    }

    TEST_STEP("Create Docker container backed by bflat image '%s'",
              bflat_image);
    dp.params.name     = bflat_image;
    dp.params.prebuilt = TRUE;
    CHECK_RC(ts_container_create(rpcs, TS_CONTAINER_TYPE_DOCKER,
                                 &dp.params, &container));
    container_created = true;

    TEST_STEP("Share source directory '%s' -> '%s'",
              src_dir, CONTAINER_SRC_DIR);
    CHECK_RC(ts_container_share_folder(&container,
                                       src_dir, CONTAINER_SRC_DIR));

    TEST_STEP("Create bflat build job: arch=%s libc=%s stdlib=%s extlib=%s file=%s",
              bflat_arch, bflat_libc,
              bflat_stdlib != NULL ? bflat_stdlib : "(default)",
              bflat_extlib != NULL ? bflat_extlib : "(none)",
              cs_file);
    {
        /* Fixed upper bound: base args + all optional flags + src + out + NULL */
        const char   *bflat_argv[36 + 4 * TSAPI_BFLAT_CODEGENOPT_MAX];
        int           bflat_argc = 0;
        unsigned int  i;
        char          own_opts[256];

#define ARGV_ADD(arg_)  bflat_argv[bflat_argc++] = (arg_)

        ARGV_ADD("bflat");
        ARGV_ADD("build");
        ARGV_ADD("-x");
        if (verbose)
            ARGV_ADD("--verbose");
        ARGV_ADD("--arch");      ARGV_ADD(bflat_arch);
        ARGV_ADD("--os");        ARGV_ADD("linux");
        ARGV_ADD("--libc");      ARGV_ADD(bflat_libc);
        if (bflat_stdlib != NULL)
        {
            ARGV_ADD("--stdlib"); ARGV_ADD(bflat_stdlib);
        }
        if (no_globalization)
            ARGV_ADD("--no-globalization");
        if (no_stacktrace_data)
            ARGV_ADD("--no-stacktrace-data");
        if (no_pthread)
            ARGV_ADD("--no-pthread");
        if (no_pie)
            ARGV_ADD("--no-pie");
        if (remove_eh)
            ARGV_ADD("--remove-eh");
        /* Every zkVM target takes its bindings this way, and the package
         * differs per target - see bflat_extlib in the package. Without it
         * even ZisK loses the console, so this is not a zisk-only switch. */
        if (bflat_extlib != NULL && strcmp(bflat_extlib, "-") != 0)
        {
            ARGV_ADD("--extlib"); ARGV_ADD(bflat_extlib);
        }
        if (bflat_define != NULL && strcmp(bflat_define, "-") != 0)
        {
            ARGV_ADD("-d"); ARGV_ADD(bflat_define);
        }
        if (bflat_codegenopt != NULL && strcmp(bflat_codegenopt, "-") != 0)
        {
            char         *opt = own_opts;
            unsigned int  own_n = 0;

            if (strlen(bflat_codegenopt) >= sizeof(own_opts))
                TEST_FAIL("bflat_codegenopt is too long");
            strcpy(own_opts, bflat_codegenopt);
            while (opt != NULL)
            {
                char *next = strchr(opt, ';');

                if (next != NULL)
                    *next++ = '\0';
                if (*opt != '\0')
                {
                    if (own_n++ == TSAPI_BFLAT_CODEGENOPT_MAX)
                        TEST_FAIL("bflat_codegenopt has more than %d values",
                                  TSAPI_BFLAT_CODEGENOPT_MAX);
                    ARGV_ADD("--codegenopt"); ARGV_ADD(opt);
                }
                opt = next;
            }
        }
        for (i = 0; i < codegenopt_n; i++)
        {
            ARGV_ADD("--codegenopt"); ARGV_ADD(codegenopt[i]);
        }
        ARGV_ADD(remote_cs_path.ptr);
        ARGV_ADD("--out"); ARGV_ADD(remote_out.ptr);
        ARGV_ADD(NULL);

#undef ARGV_ADD

        job = ts_container_run(&container, bflat_argv);
    }
    if (job == NULL)
        TEST_FAIL("Failed to create bflat build job");

    TEST_STEP("Attach output channels for logging");
    CHECK_RC(tapi_job_alloc_output_channels(job, 2, out_channels));
    CHECK_RC(tapi_job_attach_filter(TAPI_JOB_CHANNEL_SET(out_channels[0]),
                                    "bflat stdout", false, TE_LL_RING, NULL));
    CHECK_RC(tapi_job_attach_filter(TAPI_JOB_CHANNEL_SET(out_channels[1]),
                                    "bflat stderr", false, TE_LL_ERROR, NULL));

    TEST_STEP("Start bflat build");
    clock_gettime(CLOCK_MONOTONIC, &t_build_start);
    CHECK_RC(tapi_job_start(job));

    TEST_STEP("Wait for bflat to finish (timeout %d ms)", BUILD_TIMEOUT_MS);
    CHECK_RC(tapi_job_wait(job, BUILD_TIMEOUT_MS, &status));

    TEST_STEP("Check exit status");
    if (status.type != TAPI_JOB_STATUS_EXITED)
        TEST_FAIL("bflat was killed by a signal (signo=%d)", status.value);
    if (status.value != 0)
        TEST_FAIL("bflat exited with non-zero status %d", status.value);

    clock_gettime(CLOCK_MONOTONIC, &t_build_end);
    build_elapsed_ms =
        (long long)(t_build_end.tv_sec  - t_build_start.tv_sec)  * 1000LL +
        (long long)(t_build_end.tv_nsec - t_build_start.tv_nsec) / 1000000LL;

    TEST_ARTIFACT("Build time: %lld ms (cs=%s arch=%s libc=%s)",
                  build_elapsed_ms, cs_file, bflat_arch, bflat_libc);

    {
        const char *binary_stem =
            remote_out.ptr + strlen(CONTAINER_SRC_DIR) + 1;
        te_string   agent_raw_bin = TE_STRING_INIT;
        rpc_stat    st;

        te_string_append(&agent_raw_bin, "%s/%s",
                                  src_dir, binary_stem);
        RPC_AWAIT_ERROR(rpcs);
        if (rpc_stat_func(rpcs, agent_raw_bin.ptr, &st) == 0)
            TEST_ARTIFACT("Binary size: %llu bytes (cs=%s arch=%s libc=%s)",
                          (unsigned long long)st.st_size,
                          cs_file, bflat_arch, bflat_libc);
        te_string_free(&agent_raw_bin);
    }

    RING("bflat successfully compiled '%s' (arch=%s libc=%s)",
         cs_file, bflat_arch, bflat_libc);

    if (unwind_split_min >= 0)
    {
        const char *binary_stem =
            remote_out.ptr + strlen(CONTAINER_SRC_DIR) + 1;
        te_string   script = TE_STRING_INIT;
        te_string   elf = TE_STRING_INIT;
        int         unwind_status = 0;

        TEST_STEP("Check the unwind info of the binary against its code");
        /* The script is installed next to the packages, as build.c is
         * shared by them. */
        te_string_append(&script, "%s/../eh_frame_check.py", test_dir);
        te_string_append(&elf, "%s/%s", src_dir, binary_stem);

        CHECK_RC(tsapi_bflat_check_unwind(rpcs, script.ptr, elf.ptr,
                                          unwind_split_min,
                                          &unwind_status));
        te_string_free(&script);
        te_string_free(&elf);

        if (unwind_status == TSAPI_BFLAT_UNWIND_MISMATCH)
            TEST_VERDICT("The unwind info of the binary fails the check "
                         "against its code");
        if (unwind_status != TSAPI_BFLAT_UNWIND_OK)
            TEST_FAIL("eh_frame_check.py could not check the binary "
                      "(status %d)", unwind_status);
    }

    if (run)
    {
        /* binary_name = stem after "/src/" inside the container path */
        const char *binary_name = remote_out.ptr + strlen(CONTAINER_SRC_DIR) + 1;

        if (strcmp(bflat_libc, "musl") == 0 ||
            strcmp(bflat_libc, "zisk_sim") == 0)
        {
            /* The container mounts src_dir as CONTAINER_SRC_DIR, so the
             * binary path on the agent is src_dir + suffix. */
            te_string_append(&agent_binary_path, "%s/%s",
                                      src_dir, binary_name);

            TEST_STEP("Create qemu runner (qemu='%s')",
                      qemu_path != NULL ? qemu_path : TSAPI_QEMU_DEFAULT_PATH);
            CHECK_RC(tsapi_qemu_runner_create(rpcs, qemu_path, &qemu));
            qemu_created = true;

            TEST_STEP("Run '%s' under qemu-riscv64-static",
                      agent_binary_path.ptr);
            run_job = tsapi_qemu_run(&qemu, agent_binary_path.ptr, NULL);
            if (run_job == NULL)
                TEST_FAIL("Failed to create qemu run job for '%s'",
                          agent_binary_path.ptr);
        }
        else if (strcmp(bflat_libc, "zisk") == 0)
        {
            const char        *run_src_dir = src_dir;
            rcf_rpc_server    *run_rpcs    = rpcs;

            /* bflat post-processes the zisk ELF with patch_elf.py. Fixed
             * toolchains deliver the result at the requested output name;
             * older ones left it in <binary>.patched with the raw linker
             * output at the output name. Prefer the plain name, fall back
             * to .patched for old images. */
            {
                te_string probe = TE_STRING_INIT;
                te_bool   plain_exists = false;

                te_string_append(&probe, "%s/%s",
                                          src_dir, binary_name);
                RPC_AWAIT_ERROR(rpcs);
                plain_exists = (rpc_access(rpcs, probe.ptr, RPC_F_OK) == 0);
                te_string_free(&probe);

                if (plain_exists)
                    te_string_append(&agent_binary_path,
                                              "%s", binary_name);
                else
                    te_string_append(&agent_binary_path,
                                              "%s.patched", binary_name);
            }

            if (zisk_ta != NULL && strcmp(zisk_ta, ta) != 0)
            {
                te_string agent_src = TE_STRING_INIT;
                te_string agent_dst = TE_STRING_INIT;

                TEST_STEP("Create RPC server on Zisk agent '%s'", zisk_ta);
                CHECK_RC(rcf_rpc_server_create(zisk_ta, "rpcs_zisk",
                                               &zisk_rpcs));

                TEST_STEP("Create temporary directory on Zisk agent '%s'",
                          zisk_ta);
                zisk_src_dir = tapi_file_make_custom_pathname(NULL, "/tmp",
                                                              NULL);
                if (zisk_src_dir == NULL)
                    TEST_FAIL("Failed to generate temp dir name for zisk_ta");

                RPC_AWAIT_ERROR(zisk_rpcs);
                if (rpc_mkdir(zisk_rpcs, zisk_src_dir, RPC_S_IRWXU) != 0)
                    TEST_FAIL("Failed to create dir '%s' on '%s'",
                              zisk_src_dir, zisk_ta);
                zisk_src_created = true;

                TEST_STEP("Copy '%s' from '%s' to '%s'",
                          agent_binary_path.ptr, ta, zisk_ta);
                te_string_append(&agent_src, "%s/%s",
                                          src_dir, agent_binary_path.ptr);
                te_string_append(&agent_dst, "%s/%s",
                                          zisk_src_dir, agent_binary_path.ptr);
                CHECK_RC(tapi_file_copy_ta(ta, agent_src.ptr,
                                           zisk_ta, agent_dst.ptr));
                te_string_free(&agent_src);
                te_string_free(&agent_dst);

                run_src_dir = zisk_src_dir;
                run_rpcs    = zisk_rpcs;
            }

            TEST_STEP("Create Zisk runner (image='%s') on agent '%s'",
                      zisk_image != NULL ? zisk_image : TSAPI_ZISK_DEFAULT_IMAGE,
                      run_rpcs->ta);
            CHECK_RC(tsapi_zisk_runner_create(run_rpcs, zisk_image, &zisk));
            zisk_created = true;

            TEST_STEP("Run '%s/%s' in Zisk container",
                      run_src_dir, agent_binary_path.ptr);
            run_job = tsapi_zisk_run(&zisk, run_src_dir, agent_binary_path.ptr,
                                     NULL, false);
            if (run_job == NULL)
                TEST_FAIL("Failed to create Zisk run job for '%s'",
                          agent_binary_path.ptr);
        }
        else if (strcmp(bflat_libc, "airbender") == 0)
        {
            te_string input = TE_STRING_INIT;

            /* bflat writes the images Airbender loads next to the ELF:
             * <binary>.bin and <binary>.text. */
            te_string_append(&agent_binary_path, "%s", binary_name);

            te_string_append(&input, "%s/%s", src_dir, AIRBENDER_EMPTY_INPUT);
            CHECK_RC(tapi_file_create_ta(ta, input.ptr, "%s",
                                         TSAPI_AIRBENDER_EMPTY_INPUT));
            te_string_free(&input);

            TEST_STEP("Create Airbender runner (image '%s')",
                      zkvm_image != NULL ? zkvm_image
                                         : TSAPI_AIRBENDER_DEFAULT_IMAGE);
            CHECK_RC(tsapi_airbender_runner_create(rpcs, zkvm_image,
                                                   &airbender));
            airbender_created = true;
            airbender_run     = true;

            TEST_STEP("Run '%s/%s' on the Airbender simulator",
                      src_dir, agent_binary_path.ptr);
            run_job = tsapi_airbender_run(&airbender, src_dir,
                                          agent_binary_path.ptr,
                                          AIRBENDER_EMPTY_INPUT);
            if (run_job == NULL)
                TEST_FAIL("Failed to create Airbender run job for '%s'",
                          agent_binary_path.ptr);
        }
        else if (tsapi_zkvm_target_from_libc(bflat_libc, &zkvm_target))
        {
            te_string empty_input = TE_STRING_INIT;

            te_string_append(&agent_binary_path, "%s", binary_name);

            /* Both harnesses take the input path positionally and have no way
             * to say "there is none"; these programs read nothing, so hand
             * them an empty file. */
            te_string_append(&empty_input, "%s/%s",
                                      src_dir, ZKVM_EMPTY_INPUT);
            CHECK_RC(tapi_file_create_ta(ta, empty_input.ptr, "%s", ""));
            te_string_free(&empty_input);

            TEST_STEP("Create %s runner (image '%s')",
                      bflat_libc,
                      zkvm_image != NULL ? zkvm_image : "(default)");
            CHECK_RC(tsapi_zkvm_runner_create(rpcs, zkvm_target,
                                              zkvm_image, &zkvm));
            zkvm_created = true;

            TEST_STEP("Run '%s/%s' in the %s harness container",
                      src_dir, agent_binary_path.ptr, bflat_libc);
            run_job = tsapi_zkvm_run(&zkvm, src_dir, agent_binary_path.ptr,
                                     ZKVM_EMPTY_INPUT, openvm_config);
            if (run_job == NULL)
                TEST_FAIL("Failed to create %s run job for '%s'",
                          bflat_libc, agent_binary_path.ptr);
        }
        else
        {
            WARN("run=TRUE but no runner defined for bflat_libc='%s', skipping",
                 bflat_libc);
        }

        if (run_job != NULL)
        {
            te_errno wait_rc;
            int      effective_timeout = run_timeout_ms > 0
                                         ? run_timeout_ms
                                         : RUN_TIMEOUT_MS_DEFAULT;

            CHECK_RC(tapi_job_alloc_output_channels(run_job, 2, run_channels));
            {
                /*
                 * The Airbender simulator reports the end of a run only in
                 * its output, so that output is always read, from both
                 * channels.
                 */
                bool capture = !airbender_run && expected_stdout != NULL &&
                               expected_stdout[0] != '\0';
                CHECK_RC(tapi_job_attach_filter(
                             TAPI_JOB_CHANNEL_SET(run_channels[0]),
                             "runner stdout", capture, TE_LL_RING,
                             capture ? &stdout_filter : NULL));
            }
            CHECK_RC(tapi_job_attach_filter(
                         TAPI_JOB_CHANNEL_SET(run_channels[1]),
                         "runner stderr", false, TE_LL_ERROR, NULL));
            if (airbender_run)
                CHECK_RC(tapi_job_attach_filter(
                             TAPI_JOB_CHANNEL_SET(run_channels[0],
                                                  run_channels[1]),
                             "Airbender output", true, 0, &stdout_filter));

            clock_gettime(CLOCK_MONOTONIC, &t_run_start);
            CHECK_RC(tapi_job_start(run_job));

            TEST_STEP("Wait for binary to finish (timeout %d ms)",
                      effective_timeout);
            wait_rc = tapi_job_wait(run_job, effective_timeout, &run_status);
            if (TE_RC_GET_ERROR(wait_rc) == TE_EINPROGRESS)
                TEST_FAIL("Binary run timed out after %d ms", effective_timeout);
            CHECK_RC(wait_rc);

            if (run_status.type != TAPI_JOB_STATUS_EXITED)
                TEST_FAIL("Binary was killed by signal (signo=%d)",
                          run_status.value);
            /*
             * A guest that must die says so: the exception tests pin the exit
             * status the EH policy produces. Only the targets whose runner
             * reports the guest's status can assert one - ziskemu returns its
             * own, and OpenVM's TERMINATE takes an immediate, so every
             * non-zero status reaches the host as 1.
             */
            if (run_status.value != expected_status)
                TEST_FAIL("Binary exited with status %d, expected %d",
                          run_status.value, expected_status);

            clock_gettime(CLOCK_MONOTONIC, &t_run_end);
            run_elapsed_ms =
                (long long)(t_run_end.tv_sec  - t_run_start.tv_sec)  * 1000LL +
                (long long)(t_run_end.tv_nsec - t_run_start.tv_nsec) / 1000000LL;

            TEST_ARTIFACT("Run time: %lld ms (cs=%s arch=%s libc=%s)",
                          run_elapsed_ms, cs_file, bflat_arch, bflat_libc);

            if (stdout_filter != NULL)
            {
                te_errno  rd;
                char     *p;
                size_t    len;

                TEST_STEP("Read the output of the run");

                /* The Airbender filter reads two channels, and each ends. */
                do {
                    rd = tapi_job_receive(
                             TAPI_JOB_CHANNEL_SET(stdout_filter),
                             1000, &stdout_buf);
                } while (rd == 0 && (airbender_run || !stdout_buf.eos));

                /* Strip trailing CR/LF */
                p   = stdout_buf.data.ptr;
                len = (p != NULL) ? strlen(p) : 0;
                while (len > 0 &&
                       (p[len - 1] == '\n' || p[len - 1] == '\r'))
                    p[--len] = '\0';

                {
                    const char *actual = (p != NULL) ? p : "";

                    /*
                     * Containment, not equality: on the zkVM targets the
                     * program's output is not the only thing on this channel.
                     * The harness prefixes each guest line ("stdout: ALL
                     * PASS") and adds its own report - cycle count, exit
                     * code, public values - none of which the test is about.
                     * A guest that fails does not print the expected text at
                     * all, so this still catches it, and the exit status is
                     * checked separately above.
                     */
                    /*
                     * The simulator ends a run at any self-jump and at the
                     * cycle limit; only a run that ended prints its result.
                     */
                    if (airbender_run &&
                        strstr(actual, "did not finish") != NULL)
                        TEST_FAIL("The guest did not finish in "
                                  TSAPI_AIRBENDER_CYCLES " cycles");
                    if (airbender_run && strstr(actual, "Result: ") == NULL)
                        TEST_FAIL("The Airbender simulator reported no "
                                  "result:\n%s", actual);

                    if (expected_stdout != NULL &&
                        expected_stdout[0] != '\0' &&
                        strstr(actual, expected_stdout) == NULL)
                        TEST_FAIL("stdout does not contain the expected text:\n"
                                  "  expected: '%s'\n"
                                  "  actual:   '%s'",
                                  expected_stdout, actual);
                }
            }

            RING("Binary '%s' (libc=%s) ran successfully",
                 binary_name, bflat_libc);
        }
    }

    TEST_SUCCESS;

cleanup:
    if (run_job != NULL)
        CLEANUP_CHECK_RC(tapi_job_destroy(run_job, -1));


    if (qemu_created)
        tsapi_qemu_runner_destroy(&qemu);

    if (zisk_created)
        tsapi_zisk_runner_destroy(&zisk);

    if (zkvm_created)
        tsapi_zkvm_runner_destroy(&zkvm);

    if (airbender_created)
        tsapi_airbender_runner_destroy(&airbender);

    if (zisk_src_created && zisk_rpcs != NULL)
    {
        tarpc_pid_t pid;

        RPC_AWAIT_ERROR(zisk_rpcs);
        pid = rpc_te_shell_cmd(zisk_rpcs, "rm -rf %s", -1,
                               NULL, NULL, NULL, zisk_src_dir);
        if (pid > 0)
        {
            RPC_AWAIT_ERROR(zisk_rpcs);
            rpc_waitpid(zisk_rpcs, pid, NULL, 0);
        }
    }
    free(zisk_src_dir);

    if (zisk_rpcs != NULL)
        CLEANUP_CHECK_RC(rcf_rpc_server_destroy(zisk_rpcs));

    if (job != NULL)
        CLEANUP_CHECK_RC(tapi_job_destroy(job, -1));

    if (container_created)
        ts_container_destroy(&container);

    if (src_dir != NULL && rpcs != NULL)
    {
        tarpc_pid_t pid;

        RPC_AWAIT_ERROR(rpcs);
        pid = rpc_te_shell_cmd(rpcs, "rm -rf %s", -1, NULL, NULL, NULL,
                               src_dir);
        if (pid > 0)
        {
            RPC_AWAIT_ERROR(rpcs);
            rpc_waitpid(rpcs, pid, NULL, 0);
        }
    }

    te_string_free(&stdout_buf.data);
    te_string_free(&local_cs_path);
    te_string_free(&remote_cs_path);
    te_string_free(&remote_out);
    te_string_free(&extlib_path);
    te_string_free(&agent_binary_path);
    free(test_dir);
    free(src_dir);

    if (rpcs != NULL)
        CLEANUP_CHECK_RC(rcf_rpc_server_destroy(rpcs));

    TEST_END;
}