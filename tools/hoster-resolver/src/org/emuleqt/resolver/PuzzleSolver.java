// eMuleQt hoster resolver: JDownloader plugins driven by emulecored.
// GPL v3 or later, see ../../../../LICENSE
package org.emuleqt.resolver;

import java.lang.reflect.Method;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Base64;
import java.util.EnumSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.regex.Pattern;

import jd.plugins.Plugin;
import jd.plugins.PluginForHost;

import org.jdownloader.captcha.v2.Challenge;
import org.jdownloader.captcha.v2.ChallengeResponseController;
import org.jdownloader.captcha.v2.ChallengeSolver;
import org.jdownloader.captcha.v2.challenge.recaptcha.v2.RecaptchaV2Challenge;
import org.jdownloader.captcha.v2.challenge.stringcaptcha.BasicCaptchaChallenge;
import org.jdownloader.captcha.v2.challenge.stringcaptcha.CaptchaResponse;
import org.jdownloader.captcha.v2.solver.service.DialogSolverService;
import org.jdownloader.captcha.v2.solverjob.SolverJob;

/**
 * Image puzzles go to the daemon as a `puzzle` event and wait for `answer`, only after every
 * captcha solver account and JD's OCR failed (see SolverChain).
 * A reCAPTCHA whose page hands its response out (keep2share family: k2s.cc, tezfiles.com) goes
 * too, with the page's `url`: the user solves it in a browser and pastes the response.
 * Other reCAPTCHA, hCaptcha and Turnstile need the site's own page; no solver takes them, so JD
 * skips and the task ends as needsUser{puzzle}. An image puzzle left unanswered ends as needsUser{skipped},
 * one answered and refused as needsUser{wrong}.
 */
final class PuzzleSolver extends ChallengeSolver<String> {
    private static final PuzzleSolver INSTANCE = new PuzzleSolver();
    /** Wait for the user at most this long; the GUI shows the same countdown. */
    private static final long ANSWER_TIMEOUT_S = 300;
    /** A login waits this long for the captcha solvers alone; then the user may answer too, first one wins. */
    private static final int LOGIN_SOLVERS_MS = 45000;
    /** the keep2share API's captcha page: shows the response to copy */
    private static final Pattern TOKEN_PAGE = Pattern.compile("(?i)https://[^/]+/api/v\\d+/recaptcha\\.html\\?id=[\\w-]+");
    /** plugin instance → the accountCheck task that runs it */
    private static final Map<Plugin, Long> CHECKS = new ConcurrentHashMap<Plugin, Long>();
    private static final Map<Long, CompletableFuture<String>> PENDING = new ConcurrentHashMap<Long, CompletableFuture<String>>();
    /** task → how its last image puzzle ended: "skipped" (no answer) or "wrong" (answered) */
    private static final Map<Long, String> OUTCOME = new ConcurrentHashMap<Long, String>();
    private static volatile boolean ask = true;

    private PuzzleSolver() {
        super(DialogSolverService.getInstance(), 0);
    }

    /** Registers this solver next to JD's own headless ones (addSolver is private). */
    static void install() {
        final ChallengeResponseController crc = ChallengeResponseController.getInstance();
        crc.init();
        // headless JD wants MyJDownloader logins: this solver's isEnabled() starts it, which then asks on
        // the console, i.e. reads stdin. That was the request pipe once (a download hung for good);
        // stdin is empty now, but a login prompt is still no use headless.
        org.jdownloader.api.captcha.CaptchaAPISolver.getInstance().getService().getConfigV3().setEnabled(false);
        try {
            final Method m = ChallengeResponseController.class.getDeclaredMethod("addSolver", ChallengeSolver.class);
            m.setAccessible(true);
            m.invoke(crc, INSTANCE);
        } catch (final Throwable e) {
            Out.log("puzzle solver not installed: " + e.getClass().getSimpleName());
        }
    }

    /** "never": puzzles are skipped without asking. */
    static void setAsk(final boolean on) {
        ask = on;
    }

    /** @p plugin checks a login for @p task: its puzzles are that task's. */
    static void checking(final Plugin plugin, final long task) {
        CHECKS.put(plugin, task);
    }

    static void done(final Plugin plugin) {
        CHECKS.remove(plugin);
    }

    /** The accountCheck task whose login raised @p c, else null. */
    static Long checkOf(final Challenge<?> c) {
        return c.getPlugin() == null ? null : CHECKS.get(c.getPlugin());
    }

    /** How the last image puzzle of @p task ended, for needsUser{kind}; null: none was shown. */
    static String outcome(final long task) {
        return OUTCOME.get(task);
    }

    /** The hoster refused an automatic solver's answer. */
    static void refused(final long task) {
        OUTCOME.put(task, "wrong");
    }

    /** The task ended. */
    static void forget(final long task) {
        OUTCOME.remove(task);
    }

    static void answer(final long puzzle, final String text) {
        final CompletableFuture<String> f = PENDING.get(puzzle);
        if (f != null) {
            f.complete(text == null ? "" : text);
        }
    }

    @Override
    public Set<jd.plugins.CaptchaType.CAPTCHA_TYPE> getSupportedCaptchaTypes() {
        return EnumSet.of(jd.plugins.CaptchaType.CAPTCHA_TYPE.IMAGE, jd.plugins.CaptchaType.CAPTCHA_TYPE.RECAPTCHA_V2);
    }

    @Override
    public ChallengeVetoReason getUnsupportedReason(final Challenge<?> c) {
        final ChallengeVetoReason r = super.getUnsupportedReason(c);
        if (r == ChallengeVetoReason.NONE && c instanceof RecaptchaV2Challenge && tokenPage(c) == null) {
            return ChallengeVetoReason.UNSUPPORTED_BY_SOLVER;
        }
        return r;
    }

    @Override
    public boolean isEnabled() {
        return ask;
    }

    @Override
    public void solve(final SolverJob<String> job) throws InterruptedException {
        final Challenge<String> c = job.getChallenge();
        final String page = tokenPage(c);
        final BasicCaptchaChallenge bc = c instanceof BasicCaptchaChallenge ? (BasicCaptchaChallenge) c : null;
        if (bc == null && page == null) {
            return;
        }
        if (!waitForSolvers(job)) {
            return;
        }
        final long pid = c.getId().getID();
        final long task = taskOf(c);
        final CompletableFuture<String> f = new CompletableFuture<String>();
        PENDING.put(pid, f);
        OUTCOME.put(task, "skipped");
        try {
            final Map<String, Object> m = Out.event(task, "puzzle");
            m.put("puzzle", pid);
            m.put("kind", bc != null ? "image" : "browser");
            if (bc != null) {
                m.put("image", Base64.getEncoder().encodeToString(Files.readAllBytes(bc.getImageFile().toPath())));
            } else {
                m.put("url", page);
            }
            m.put("host", c.getHost());
            if (bc != null && c.getExplain() != null) {
                m.put("explain", c.getExplain());
            }
            m.put("timeout", ANSWER_TIMEOUT_S);
            Out.send(m);
            final String got = f.get(ANSWER_TIMEOUT_S, TimeUnit.SECONDS);
            // a pasted response may carry line breaks
            final String text = bc != null ? got : got.replaceAll("\\s+", "");
            if (!text.isEmpty()) {
                // a captcha error after this: the hoster took the answer as wrong
                OUTCOME.put(task, "wrong");
                job.addAnswer(new CaptchaResponse(c, this, text));
            }
        } catch (final TimeoutException | java.util.concurrent.ExecutionException | java.io.IOException e) {
            // no answer: JD skips the puzzle
        } finally {
            PENDING.remove(pid);
            // answered, timed out, or a solver was faster: no window needs it any more
            final Map<String, Object> end = Out.event(0, "puzzleEnd");
            end.put("puzzle", pid);
            Out.send(end);
        }
    }

    /** The page of @p c's reCAPTCHA where a user gets the response, else null. */
    private static String tokenPage(final Challenge<?> c) {
        if (!(c instanceof RecaptchaV2Challenge)) {
            return null;
        }
        final jd.http.Browser b = ((RecaptchaV2Challenge) c).getPluginBrowser();
        final String url = b == null || b.getRequest() == null ? null : b.getURL();
        return url != null && TOKEN_PAGE.matcher(url).matches() ? url : null;
    }

    /**
     * Paid solvers and JD's OCR first: wait until all of them gave up (a login: LOGIN_SOLVERS_MS at
     * most, a solver may take minutes and the user waits for the check). False: one solved it.
     * SolverChain orders them ahead of us; JD would still start us after their head start.
     */
    private boolean waitForSolvers(final SolverJob<String> job) throws InterruptedException {
        final List<ChallengeSolver<String>> others = new ArrayList<ChallengeSolver<String>>();
        for (final ChallengeSolver<String> s : job.getSolverList()) {
            if (s != this && SolverChain.automatic(s)) {
                others.add(s);
            }
        }
        if (!others.isEmpty()) {
            try {
                job.waitFor(this, checkOf(job.getChallenge()) != null ? LOGIN_SOLVERS_MS : 0, others.toArray(new ChallengeSolver<?>[0]));
            } catch (final InterruptedException e) {
                if (job.isSolved()) {
                    return false;
                }
                throw e;
            }
        }
        if (job.isSolved()) {
            return false;
        }
        if (others.stream().anyMatch(s -> s instanceof org.jdownloader.captcha.v2.PluginChallengeSolver)) {
            Out.warn("captcha for " + job.getChallenge().getHost() + (others.stream().allMatch(job::isDone)
                    ? ": all captcha solvers failed, asking you" : ": captcha solvers still busy, asking you too"));
        }
        return true;
    }

    /** The task whose login or download asked, else 0. */
    private static long taskOf(final Challenge<?> c) {
        final Long check = checkOf(c);
        if (check != null) {
            return check;
        }
        final Plugin p = c.getPlugin();
        if (p instanceof PluginForHost) {
            final jd.plugins.DownloadLink dl = ((PluginForHost) p).getDownloadLink();
            final Long id = dl == null ? null : OpenTask.taskOfLink(dl);
            if (id != null) {
                return id;
            }
        }
        return 0;
    }
}
