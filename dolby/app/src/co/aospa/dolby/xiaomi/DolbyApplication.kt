/*
 * SPDX-License-Identifier: Apache-2.0
 */

package co.aospa.dolby.xiaomi

import android.app.Application
import android.util.Log

private const val TAG = "XiaomiDolby-App"

/** Turns the effect on whenever the process starts, also when it was killed long after the boot. */
class DolbyApplication : Application() {

    override fun onCreate() {
        super.onCreate()
        try {
            DolbyController.getInstance(this)
        } catch (e: RuntimeException) {
            // Without the audio service there is nothing to do yet, the boot receiver tries again
            Log.e(TAG, "no effect yet", e)
        }
    }
}
