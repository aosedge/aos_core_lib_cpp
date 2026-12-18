/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_IAM_CERTHANDLER_ITF_HSMDATASTORAGE_HPP_
#define AOS_CORE_IAM_CERTHANDLER_ITF_HSMDATASTORAGE_HPP_

#include <core/common/tools/error.hpp>
#include <core/common/tools/string.hpp>

namespace aos::iam::certhandler {

/**
 * Stores application data objects in the HSM token of a certificate module.
 */
class HSMDataStorageItf {
public:
    /**
     * Destroys object instance.
     */
    virtual ~HSMDataStorageItf() = default;

    /**
     * Returns the value of the application data object.
     *
     * @param storageID certificate storage ID.
     * @param label data object label.
     * @param[out] value data object value.
     * @return Error: eNotFound if there is no such storage or object, or the token is not initialized.
     */
    virtual Error GetHSMData(const String& storageID, const String& label, String& value) = 0;

    /**
     * Stores the application data object: the existing object, if any, is replaced by a new one with the given value.
     *
     * @param storageID certificate storage ID.
     * @param label data object label.
     * @param value data object value.
     * @return Error: eNotFound if there is no such storage, eWrongState if the token is not initialized.
     */
    virtual Error SetHSMData(const String& storageID, const String& label, const String& value) = 0;

    /**
     * Removes the application data object. Succeeds if there is no such object or the token is not initialized.
     *
     * @param storageID certificate storage ID.
     * @param label data object label.
     * @return Error: eNotFound if there is no such storage.
     */
    virtual Error RemoveHSMData(const String& storageID, const String& label) = 0;
};

} // namespace aos::iam::certhandler

#endif
