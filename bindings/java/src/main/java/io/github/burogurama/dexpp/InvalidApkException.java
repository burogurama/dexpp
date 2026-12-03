package io.github.burogurama.dexpp;

/**
 * The file is not a ZIP archive, the APK has no {@code classes.dex}, or its manifest or resource
 * table is there but cannot be decoded. Its code is {@link ErrorCode#INVALID_APK}.
 */
public class InvalidApkException extends DexppException {
    private static final long serialVersionUID = 1L;

    /**
     * Makes the exception.
     *
     * @param message what went wrong
     */
    public InvalidApkException(String message) {
        super(ErrorCode.INVALID_APK, message);
    }
}
