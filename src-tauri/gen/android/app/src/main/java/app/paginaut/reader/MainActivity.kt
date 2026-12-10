package app.paginaut.reader

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.os.Build
import android.view.WindowManager
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.os.Bundle
import androidx.activity.enableEdgeToEdge

class MainActivity : TauriActivity() {
  override fun onCreate(savedInstanceState: Bundle?) {
    catchCrashes(applicationContext)
    enableEdgeToEdge()
    applySecure(this, getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean("secure", false))
    // Checked before the page starts: a refused copy reads no file (PaginautPlugin checks `refused`)
    // and shows RefusedActivity in its place.
    val extra = extraPermissions()
    refused = extra.isNotEmpty()
    // Brought back after Android ended the app in the background (or from Recent apps): the intent is
    // the one it was first started with, already handled then. A file another app lent then can't be
    // read again (its permission ended with that visit), so it isn't taken as newly sent (PaginautPlugin.load).
    restored = savedInstanceState != null || (intent.flags and Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0
    super.onCreate(savedInstanceState)
    if (refused) {
      startActivity(Intent(this, RefusedActivity::class.java).putStringArrayListExtra(RefusedActivity.EXTRA, ArrayList(extra)))
      finish()
    }
  }

  /**
   * A file sent while Paginaut is already in Recent apps. When Android had ended it in the background, it builds the
   * activity again with its first intent and hands this one over straight after, before the page and PaginautPlugin
   * have loaded (so the plugin's own onNewIntent never hears it). Kept as the activity's intent, the plugin takes it
   * as it loads (PaginautPlugin.load), and it's a file newly sent, not the one from before (`restored`). An intent
   * without a file (the launcher's, on some phones) changes nothing: the page still comes back as it was.
   */
  override fun onNewIntent(intent: Intent) {
    if (sentDoc(intent) != null) {
      setIntent(intent)
      restored = false
    }
    super.onNewIntent(intent)
  }

  companion object {
    /** This copy asks for permissions Paginaut doesn't use: it opens and lists nothing. */
    @Volatile
    var refused = false

    /** This start brings back a page Android ended in the background (see onCreate). */
    @Volatile
    var restored = false

    private const val PREFS = "paginaut"

    /** The file an intent sends ("Open with", Share), if it sends one. */
    fun sentDoc(intent: Intent?): android.net.Uri? = when (intent?.action) {
      Intent.ACTION_VIEW -> intent.data
      Intent.ACTION_SEND -> @Suppress("DEPRECATION") (intent.getParcelableExtra(Intent.EXTRA_STREAM) as? android.net.Uri)
      else -> null
    }

    /**
     * Sent files the page took, newest first (the last 32). Android brings an ended app back with the intent it was
     * first started with, however many files came after it: one the page took then is done with (and its permission
     * is gone), one it never took (Home pressed at once, and Android ended the app) is still to be opened.
     */
    fun markTaken(context: Context, uri: android.net.Uri) {
      val prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
      val list = listOf(uri.toString()) + taken(context).filter { it != uri.toString() }
      prefs.edit().putString(TAKEN, list.take(32).joinToString(SEP)).apply()
    }

    fun wasTaken(context: Context, uri: android.net.Uri): Boolean = uri.toString() in taken(context)

    private const val TAKEN = "taken"

    private fun taken(context: Context): List<String> =
      context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(TAKEN, null)?.split(SEP)?.filter { it.isNotEmpty() } ?: emptyList()

    /** Between the addresses kept (a space never appears unescaped in a URI). */
    private const val SEP = " "

    @Volatile
    private var catching = false

    /**
     * An uncaught Kotlin or Java exception is written down before Android ends the app: raw, into the log folder's
     * crash-pending.txt, which the Rust side cleans of paths and names into the error log at the next start
     * (errlog.rs). Then Android's own handler does what it always does.
     */
    fun catchCrashes(context: Context) {
      if (catching) return
      catching = true
      val dir = java.io.File(context.applicationInfo.dataDir, "logs")
      val before = Thread.getDefaultUncaughtExceptionHandler()
      Thread.setDefaultUncaughtExceptionHandler { thread, e ->
        try {
          dir.mkdirs()
          val pending = java.io.File(dir, "crash-pending.txt")
          // A few crashes at most: a crash at every start mustn't grow the file without end.
          if (!pending.exists() || pending.length() < 64 * 1024) {
            val trace = android.util.Log.getStackTraceString(e).lineSequence().take(40).joinToString("\n")
            pending.appendText("Uncaught ${e.javaClass.name} on thread ${thread.name}:\n$trace\n\u001e\n")
          }
        } catch (_: Throwable) {
        }
        before?.uncaughtException(thread, e)
      }
    }

    /** Hide from screenshots, for the next start (the page's setting is the one shown). */
    fun rememberSecure(context: Context, on: Boolean) {
      context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean("secure", on).apply()
    }

    /** Android's secure window on or off (on the UI thread, or before the window shows). */
    fun applySecure(activity: Activity, on: Boolean) {
      if (on) activity.window.addFlags(WindowManager.LayoutParams.FLAG_SECURE)
      else activity.window.clearFlags(WindowManager.LayoutParams.FLAG_SECURE)
      // Android 13+: no preview in Recent apps either way the flag is read.
      if (Build.VERSION.SDK_INT >= 33) activity.setRecentsScreenshotEnabled(!on)
    }
  }

  /**
   * Permissions this copy of Paginaut asks Android for beyond the ones it uses: reading storage
   * (only once you turn on all-files access) and one AndroidX adds for its own private broadcasts.
   * Debug builds also have the internet, to load the page from the computer building them. Anything
   * else means someone changed the app (or a library slipped one in: app/build.gradle.kts stops
   * such a release from being built).
   */
  private fun extraPermissions(): List<String> {
    val debug = applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE != 0
    val allowed = setOf(
      "android.permission.MANAGE_EXTERNAL_STORAGE",
      "android.permission.READ_EXTERNAL_STORAGE",
      "$packageName.DYNAMIC_RECEIVER_NOT_EXPORTED_PERMISSION",
    ) + if (debug) setOf("android.permission.INTERNET") else emptySet()
    val asked = try {
      @Suppress("DEPRECATION")
      packageManager.getPackageInfo(packageName, PackageManager.GET_PERMISSIONS).requestedPermissions?.toList() ?: emptyList()
    } catch (_: Exception) {
      emptyList()
    }
    return asked.filter { it !in allowed }
  }
}
