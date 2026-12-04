// Copyright 2026, Leia Inc.
// SPDX-License-Identifier: BSL-1.0
package org.freedesktop.monado.ipc

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** The registry is exported, so its table must stay bounded (P2b review). */
class SessionTableTest {

    private fun entry(token: String, uid: Int, key: Int, t: Long) =
        SessionTable.Entry(token, uid, "pkg$uid", 1000 + key, key, 0, 1, true, 1, true, true, t)

    @Test
    fun ninthReportFromOneUidEvictsItsOldest() {
        val table = SessionTable<String>(perUidCap = 8, globalCap = 64)
        for (k in 1..8) table.put(entry("p", uid = 10, key = k, t = k.toLong()))
        assertEquals(8, table.size)
        table.put(entry("p", uid = 10, key = 9, t = 9))
        assertEquals(8, table.size)
        val keys = table.snapshot().map { it.sessionKey }
        assertFalse("oldest (key 1) evicted", keys.contains(1))
        assertTrue(keys.contains(9))
    }

    @Test
    fun oneUidCannotEvictAnother() {
        val table = SessionTable<String>(perUidCap = 8, globalCap = 64)
        table.put(entry("other", uid = 20, key = 1, t = 0))
        for (k in 1..50) table.put(entry("p$k", uid = 10, key = k, t = k.toLong()))
        assertEquals(1, table.snapshot().count { it.uid == 20 })
        assertEquals(8, table.snapshot().count { it.uid == 10 })
    }

    @Test
    fun globalCapHolds() {
        val table = SessionTable<String>(perUidCap = 8, globalCap = 64)
        for (u in 1..20) for (k in 1..8) table.put(entry("p$u", uid = u, key = k, t = (u * 100 + k).toLong()))
        assertEquals(64, table.size)
    }

    @Test
    fun updatingAnEntryDoesNotEvict() {
        val table = SessionTable<String>(perUidCap = 2, globalCap = 64)
        table.put(entry("p", 10, 1, 1))
        table.put(entry("p", 10, 2, 2))
        table.put(entry("p", 10, 1, 3)) // same session, new state
        assertEquals(2, table.size)
    }

    @Test
    fun evictionReportsOrphanedTokens() {
        val table = SessionTable<String>(perUidCap = 1, globalCap = 64)
        table.put(entry("a", 10, 1, 1))
        val orphans = table.put(entry("b", 10, 1, 2))
        assertEquals(setOf("a"), orphans)
    }

    @Test
    fun removeTokenDropsItsSessions() {
        val table = SessionTable<String>()
        table.put(entry("a", 10, 1, 1))
        table.put(entry("a", 10, 2, 2))
        table.put(entry("b", 11, 1, 3))
        assertEquals(2, table.removeToken("a"))
        assertEquals(1, table.size)
    }
}
