/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package vendor.oplus.hardware.cryptoeng;

@VintfStability
interface ICryptoeng {
    byte[] cryptoeng_invoke_command(in byte[] cmd);
}
