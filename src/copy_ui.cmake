if(EXISTS "${UI_DIST}/index.html")
    file(COPY "${UI_DIST}/" DESTINATION "${UI_DEST}")
endif()
