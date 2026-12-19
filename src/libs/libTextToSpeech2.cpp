#include "common/abi.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "loader/symbolDatabase.h"

namespace Libs {

LIB_VERSION("TextToSpeech2", 1, "TextToSpeech2", 1, 1);

namespace TextToSpeech2 {

static int KYTY_SYSV_ABI TextToSpeech2Initialize() {
	PRINT_NAME();

	return OK;
}

static int KYTY_SYSV_ABI TextToSpeech2Open() {
	PRINT_NAME();

	return OK;
}

// Close is valid even when the current compatibility stub for Open allocated
// nothing. Its opaque argument is not owned by this stub and must not be touched.
static int KYTY_SYSV_ABI TextToSpeech2Close([[maybe_unused]] void* context) {
	PRINT_NAME();
	return OK;
}

static int KYTY_SYSV_ABI TextToSpeech2GetSpeechStatus() {
	PRINT_NAME();

	return OK;
}

static int KYTY_SYSV_ABI TextToSpeech2Cancel() {
	PRINT_NAME();

	return OK;
}

} // namespace TextToSpeech2

LIB_DEFINE(InitTextToSpeech2_1) {
	LIB_FUNC("UOjiprYwVNw", TextToSpeech2::TextToSpeech2Initialize);
	LIB_FUNC("X0HZNbSiqyg", TextToSpeech2::TextToSpeech2Open);
	LIB_FUNC("t4e879M-cSw", TextToSpeech2::TextToSpeech2Close);
	LIB_FUNC("08JSg9p6bgQ", TextToSpeech2::TextToSpeech2GetSpeechStatus);
	LIB_FUNC("2jiIxUmcsGo", TextToSpeech2::TextToSpeech2Cancel);
}

} // namespace Libs
