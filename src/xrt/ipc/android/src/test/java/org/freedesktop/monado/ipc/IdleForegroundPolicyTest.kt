// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Host unit tests of the main service's idle foreground rule.
 */
package org.freedesktop.monado.ipc

import org.freedesktop.monado.ipc.IdleForegroundPolicy.Mode
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class IdleForegroundPolicyTest {
    private fun mode(sdk: Int, satellite: Boolean, prop: String?): Mode =
        IdleForegroundPolicy.decide(sdk, satellite, prop).mode

    @Test
    fun android14AndLaterIsNeverChanged() {
        for (sdk in listOf(34, 35, 36)) {
            for (prop in listOf(null, "", "0", "1", "2")) {
                assertEquals(Mode.ALWAYS_FOREGROUND, mode(sdk, false, prop))
            }
        }
    }

    @Test
    fun beforeAndroid10IsNeverChanged() {
        assertEquals(Mode.ALWAYS_FOREGROUND, mode(28, false, null))
        assertEquals(Mode.ALWAYS_FOREGROUND, mode(28, false, "1"))
    }

    @Test
    fun satellitesAreNeverChanged() {
        for (sdk in listOf(29, 31, 33, 34)) {
            assertEquals(Mode.ALWAYS_FOREGROUND, mode(sdk, true, null))
            assertEquals(Mode.ALWAYS_FOREGROUND, mode(sdk, true, "1"))
        }
    }

    @Test
    fun defaultDetachesUpToAndroid13() {
        for (sdk in 29..33) {
            for (prop in listOf(null, "", "1", " 1 ", "anything")) {
                assertEquals(Mode.DETACH_AFTER_START, mode(sdk, false, prop))
            }
        }
    }

    @Test
    fun zeroIsTheOldBehaviour() {
        for (sdk in 29..33) {
            for (prop in listOf("0", " 0", "false", "FALSE")) {
                assertEquals(Mode.ALWAYS_FOREGROUND, mode(sdk, false, prop))
            }
        }
    }

    @Test
    fun theReasonNamesTheProperty() {
        val reason = IdleForegroundPolicy.decide(33, false, "0").reason
        assertTrue(reason.contains(IdleForegroundPolicy.PROPERTY))
    }
}
