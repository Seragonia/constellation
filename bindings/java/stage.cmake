# Copies the JNI library into the jar's staging tree beside its SHA-256, which the loader checks after extraction.
get_filename_component(name ${LIB} NAME)
file(COPY ${LIB} DESTINATION ${DEST})
file(SHA256 ${LIB} hash)
file(WRITE ${DEST}/${name}.sha256 "${hash}\n")
