
INCLUDE_DIRECTORIES(${CMAKE_SOURCE_DIR}/include
                    ${CMAKE_SOURCE_DIR}/libmysqld/include
                    ${CMAKE_SOURCE_DIR}/sql
                    )


ADD_DEFINITIONS(-DEMBEDDED_LIBRARY -UMYSQL_CLIENT)


MYSQL_ADD_EXECUTABLE(test-connect-t test-connect.cc
               COMPONENT Test)
TARGET_LINK_LIBRARIES(test-connect-t mysqlserver )
MY_ADD_TEST(test-connect)

IF(UNIX)
SET_TARGET_PROPERTIES(test-connect-t PROPERTIES ENABLE_EXPORTS TRUE)
ENDIF()

MYSQL_ADD_EXECUTABLE(test-restart-t test-restart.cc
               COMPONENT Test)
TARGET_LINK_LIBRARIES(test-restart-t mysqlserver)
# The error messages (errmsg.sys) are needed to start the server
ADD_DEPENDENCIES(test-restart-t GenError)
TARGET_COMPILE_DEFINITIONS(test-restart-t PRIVATE
  TEST_RESTART_DATADIR="${CMAKE_CURRENT_BINARY_DIR}/test-restart-datadir"
  TEST_RESTART_LC_MESSAGES_DIR="${CMAKE_BINARY_DIR}/sql/share"
  TEST_RESTART_CHARSETS_DIR="${CMAKE_SOURCE_DIR}/sql/share/charsets/")
MY_ADD_TEST(test-restart)
IF(UNIX)
SET_TARGET_PROPERTIES(test-restart-t PROPERTIES ENABLE_EXPORTS TRUE)
ENDIF()
