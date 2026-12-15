package com.aliothmoon.maafw.root

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Binder
import android.os.Bundle
import android.os.IBinder
import android.os.Process
import timber.log.Timber

class RootServiceBootstrapProvider : ContentProvider() {

    override fun onCreate(): Boolean = true

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle? {
        if (method != RootServiceBootstrapRegistry.METHOD_ATTACH_REMOTE_SERVICE || extras == null) {
            return super.call(method, arg, extras)
        }
        val callingUid = Binder.getCallingUid()
        // 默认后端降到 shell(2000)；开启云手机 Root 保权兼容（--preserve-root）时回投方为 root(0)
        if (!isAllowedBootstrapCallerUid(callingUid)) {
            Timber.w("Rejecting root bootstrap caller uid=%s", callingUid)
            return null
        }

        val token = extras.getString(RootServiceBootstrapRegistry.KEY_TOKEN)
            ?: return null
        val binder = extras.getBinder(RootServiceBootstrapRegistry.KEY_SERVICE_BINDER)
            ?: return null

        val appBinder = RootServiceBootstrapRegistry.attach(token, binder) ?: run {
            Timber.w("Root bootstrap token not found: %s", token.take(8))
            return null
        }

        return Bundle().apply {
            putBinder(RootServiceBootstrapRegistry.KEY_APP_BINDER, appBinder)
            putInt(RootServiceBootstrapRegistry.KEY_APP_PID, Process.myPid())
            putBoolean(
                RootServiceBootstrapRegistry.KEY_VD_FOCUS_BOOST,
                RootServiceBootstrapRegistry.virtualDisplayFocusBoostProvider(),
            )
        }
    }

    override fun query(
        uri: Uri,
        projection: Array<out String>?,
        selection: String?,
        selectionArgs: Array<out String>?,
        sortOrder: String?
    ): Cursor? = null

    override fun getType(uri: Uri): String? = null

    override fun insert(uri: Uri, values: ContentValues?): Uri? = null

    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0

    override fun update(
        uri: Uri,
        values: ContentValues?,
        selection: String?,
        selectionArgs: Array<out String>?
    ): Int = 0

    internal companion object {
        /** 仅放行 shell(2000) 与 Root 保权兼容模式下的 root(0)，拒绝任意普通应用 UID 回投。 */
        fun isAllowedBootstrapCallerUid(uid: Int): Boolean =
            uid == Process.SHELL_UID || uid == Process.ROOT_UID
    }
}
