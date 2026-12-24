#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef NNG_SUPP_ZSTD
#include <zstd.h>
#endif

#include "mqtt_nano_paho.h"
#include "core/nng_impl.h"
#include "supplemental/mqtt/mqtt_msg.h"
#include "mqtt_qos_db.h"
#include "nng/mqtt/mqtt_client.h"
#include "nng/supplemental/nanolib/file.h"

#define URI_TCP "mqtt-tcp://"
#define URI_UDS "mqtt-uds://"
#define URI_WS "ws://"
#define URI_WSS "wss://"
#define URI_SSL "tls+mqtt-tcp://"


#ifdef NNG_SUPP_TLS
#include "nng/supplemental/tls/tls.h"
#endif

static const char *UTF8_char_validate(int len, const char *data);
static property *MQTTProperties_to_property_list(const MQTTProperties *props);
static MQTTProperties property_list_to_MQTTProperties(const property *plist);

static char *
datadup(const MQTTLenString *str)
{
	char *temp = malloc(str->len);
	if (temp)
		memcpy(temp, str->data, str->len);
	return temp;
}

int MQTTLastTLS_errno(void)
{
#ifdef NNG_SUPP_TLS
	nng_tls_config *tls_cfg;
	int rv = nng_tls_config_alloc(&tls_cfg, NNG_TLS_MODE_CLIENT);
	if (rv != 0) {
		return -rv;
	}
	int tls_errno = nng_tls_config_version(tls_cfg, NNG_TLS_1_3, NNG_TLS_1_0);
	nng_tls_config_free(tls_cfg);
	return -tls_errno;
#else
	return -NNG_ENOTSUP;
#endif
}

const char *MQTTAsync_strerror(int code)
{
	static char buf[30];
	int chars = 0;

	switch (code)
	{
	case MQTTASYNC_SUCCESS:
		return "Success";
	case MQTTASYNC_FAILURE:
		return "Failure";
	case MQTTASYNC_PERSISTENCE_ERROR:
		return "Persistence error";
	case MQTTASYNC_DISCONNECTED:
		return "Disconnected";
	case MQTTASYNC_MAX_MESSAGES_INFLIGHT:
		return "Maximum in-flight messages amount reached";
	case MQTTASYNC_BAD_UTF8_STRING:
		return "Invalid UTF8 string";
	case MQTTASYNC_NULL_PARAMETER:
		return "Invalid (NULL) parameter";
	case MQTTASYNC_TOPICNAME_TRUNCATED:
		return "Topic containing NULL characters has been truncated";
	case MQTTASYNC_BAD_STRUCTURE:
		return "Bad structure";
	case MQTTASYNC_BAD_QOS:
		return "Invalid QoS value";
	case MQTTASYNC_NO_MORE_MSGIDS:
		return "Too many pending commands";
	case MQTTASYNC_OPERATION_INCOMPLETE:
		return "Operation discarded before completion";
	case MQTTASYNC_MAX_BUFFERED_MESSAGES:
		return "No more messages can be buffered";
	case MQTTASYNC_SSL_NOT_SUPPORTED:
		return "SSL is not supported";
	case MQTTASYNC_BAD_PROTOCOL:
		return "Invalid protocol scheme";
	case MQTTASYNC_BAD_MQTT_OPTION:
		return "Options for wrong MQTT version";
	case MQTTASYNC_WRONG_MQTT_VERSION:
		return "Client created for another version of MQTT";
	case MQTTASYNC_0_LEN_WILL_TOPIC:
		return "Zero length will topic on connect";
	case MQTTASYNC_COMMAND_IGNORED:
		return "Connect or disconnect command ignored";
	}

	chars = snprintf(buf, sizeof(buf), "Unknown error code %d", code);
	if (chars >= sizeof(buf))
	{
		buf[sizeof(buf) - 1] = '\0';
		nng_log_info("LOG_ERROR", "Error writing %d chars with snprintf", chars);
	}
	return buf;
}

/**
 * Validate a single UTF-8 character
 * @param len the length of the string in "data"
 * @param data the bytes to check for a valid UTF-8 char
 * @return pointer to the start of the next UTF-8 character in "data"
 */
static const char* UTF8_char_validate(int len, const char* data)
{
	int good = 0;
	int charlen = 2;
	int i, j;
	const char *rc = NULL;

	if (data == NULL)
		goto exit;	/* don't have data, can't continue */

	/* first work out how many bytes this char is encoded in */
	if ((data[0] & 128) == 0)
		charlen = 1;
	else if ((data[0] & 0xF0) == 0xF0)
		charlen = 4;
	else if ((data[0] & 0xE0) == 0xE0)
		charlen = 3;

	if (charlen > len)
		goto exit;	/* not enough characters in the string we were given */

	for (i = 0; i < (int)ARRAY_SIZE(valid_ranges); ++i)
	{ /* just has to match one of these rows */
		if (valid_ranges[i].len == charlen)
		{
			good = 1;
			for (j = 0; j < charlen; ++j)
			{
				if (data[j] < valid_ranges[i].bytes[j].lower ||
						data[j] > valid_ranges[i].bytes[j].upper)
				{
					good = 0;  /* failed the check */
					break;
				}
			}
			if (good)
				break;
		}
	}

	if (good)
		rc = data + charlen;
	exit:
	return rc;
}

/**
 * Validate a length-delimited string has only UTF-8 characters
 * @param len the length of the string in "data"
 * @param data the bytes to check for valid UTF-8 characters
 * @return 1 (true) if the string has only UTF-8 characters, 0 (false) otherwise
 */
int UTF8_validate(int len, const char* data)
{
	const char* curdata = NULL;
	int rc = 0;

	if (len == 0 || data == NULL)
	{
		rc = 1;
		goto exit;
	}
	curdata = UTF8_char_validate(len, data);
	while (curdata && (curdata < data + len))
		curdata = UTF8_char_validate((int)(data + len - curdata), curdata);

	rc = curdata != NULL;
exit:
	return rc;
}

/**
 * Validate a null-terminated string has only UTF-8 characters
 * @param string the string to check for valid UTF-8 characters
 * @return 1 (true) if the string has only UTF-8 characters, 0 (false) otherwise
 */
int UTF8_validateString(const char* string)
{
	int rc = 0;

	if (string != NULL)
	{
		rc = UTF8_validate((int)strlen(string), string);
	}
	return rc;
}

void MQTTAsync_free(void *memory)
{
	free(memory);
}

void MQTTAsync_freeMessage(MQTTAsync_message **message)
{
	MQTTProperties_free(&(*message)->properties);
	free((*message)->payload);
	free(*message);
	*message = NULL;
}

int
MQTTProperty_getType(enum MQTTPropertyCodes value)
{
	int i, rc = -1;

	for (i = 0; i < (int)ARRAY_SIZE(namesToTypes); ++i) {
		if (namesToTypes[i].name == value) {
			rc = namesToTypes[i].type;
			break;
		}
	}
	return rc;
}

const char *
MQTTPropertyName(enum MQTTPropertyCodes value)
{
	int         i      = 0;
	const char *result = NULL;

	for (i = 0; i < (int)ARRAY_SIZE(nameToString); ++i) {
		if (nameToString[i].value == value) {
			result = nameToString[i].name;
			break;
		}
	}
	return result;
}

void
MQTTProperties_free(MQTTProperties *props)
{
	int i = 0;

	if (props == NULL)
		return;
	for (i = 0; i < props->count; ++i) {
		int id   = props->array[i].identifier;
		int type = MQTTProperty_getType(id);

		switch (type) {
		case MQTTPROPERTY_TYPE_BINARY_DATA:
		case MQTTPROPERTY_TYPE_UTF_8_ENCODED_STRING:
		case MQTTPROPERTY_TYPE_UTF_8_STRING_PAIR:
			free(props->array[i].value.data.data);
			if (type == MQTTPROPERTY_TYPE_UTF_8_STRING_PAIR)
				free(props->array[i].value.value.data);
			break;
		}
	}
	if (props->array)
		free(props->array);
	memset(props, '\0', sizeof(MQTTProperties)); /* zero all fields */
}

static
MQTTAsync_message* prepare_paho_msg(nng_msg *msg)
{
	MQTTAsync_message *mm = NULL;
	MQTTAsync_message initialized = MQTTAsync_message_initializer;
	int rc = 0;

	if ((mm = nni_alloc(sizeof(MQTTAsync_message))) == NULL)
		goto exit;
	memcpy(mm, &initialized, sizeof(MQTTAsync_message));

    uint8_t *payload;
	uint32_t payload_len;
    payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
    if ((mm->payload = nni_alloc(payload_len)) == NULL)
    {
        nni_free(mm, payload_len);
        goto exit;
    }
    memcpy(mm->payload, payload, payload_len);
    mm->payloadlen = payload_len;
	mm->qos = nng_mqtt_msg_get_publish_qos(msg);
    mm->retained = nng_mqtt_msg_get_publish_retain(msg) == true ?  1 : 0;
	if (mm->qos > 0)
        mm->dup = nng_mqtt_msg_get_publish_dup(msg) == true ? 1 : 0;
    else {
        mm->dup = 0;
    }

	mm->msgid = nng_mqtt_msg_get_publish_packet_id(msg);

	property *pub_prop = nng_mqtt_msg_get_publish_property(msg);

	if (pub_prop != NULL) {
		mm->properties = property_list_to_MQTTProperties(pub_prop);
	}

    return mm;
exit:
    return NULL;
}

static void
recv_callback(nng_mqtt_client *client, nng_msg *msg, void *arg, int rv)
{
	nng_aio    *aio = client->recv_aio;
	uint32_t    count, len;
	uint8_t    *code;
	MQTTAsyncs *handle = arg;
	MQTTAsync_message *mm;

	if (msg == NULL)
		return;
	switch (nng_mqtt_msg_get_packet_type(msg)) {
	case NNG_MQTT_PUBLISH:
        mm = prepare_paho_msg(msg);
        const char *buf = nng_mqtt_msg_get_publish_topic(msg, &len);
        char *topic = nni_zalloc(len + 1);
        memcpy(topic, buf, len);
        // need to copy topic only
        handle->ma(handle->maContext, topic, len, mm);
		break;
	case NNG_MQTT_DISCONNECT:
        if (handle->disconnect.onSuccess) {
            (*(handle->publish.onSuccess))(handle->publish.context, NULL);
        }
		break;
	default:
		printf("Sending in async way is done.\n");
		break;
	}
	nng_log_debug("test", "aio mqtt result %d \n", rv);
	nng_msg_free(msg);
}

static void
send_callback(nng_mqtt_client *client, nng_msg *msg, void *arg, int rv) {
	nng_aio *        aio    = client->send_aio;
	uint32_t         count;
	uint16_t         token;
	uint8_t *        code;
    MQTTAsyncs *handle  = arg;

    nng_mtx_lock(client->mtx);
	nng_log_debug("send_callback", "enter cb! msg %p rv %d", msg, rv);
	// check msg type first!
    if (rv == 0 && handle->publish.onSuccess) {
        MQTTAsync_successData data;
		uint32_t *token_ptr = nng_aio_get_input(aio, 0);
		if (token_ptr != NULL) {
			data.token = *token_ptr;
			nng_free(token_ptr, sizeof(uint32_t));
			nng_aio_set_input(aio, 0, NULL);
		}
        // data.alt.pub.destinationName = NULL;
        // uint32_t payload_len;
        // data.alt.pub.message.payload = nng_mqtt_msg_get_publish_payload(msg, &payload_len);
        // data.alt.pub.message.payloadlen = payload_len;
        // data.alt.pub.message.qos = nng_mqtt_msg_get_publish_qos(msg);
        // data.alt.pub.message.retained = nng_mqtt_msg_get_publish_retain(msg);
		nng_log_debug("send_callback", "publish cb! msg %p token %ld", msg, data.token);
        (*(handle->publish.onSuccess))(handle->publish.context, &data);
    } else if (rv == 0 && handle->publish.onSuccess5) {
        MQTTAsync_successData5 data = MQTTAsync_successData5_initializer;
		data.token = handle->publish.token;
		uint32_t *token_ptr = nng_aio_get_input(aio, 0);
		if (token_ptr != NULL) {
			data.token = *token_ptr;
			nng_free(token_ptr, sizeof(uint32_t));
			nng_aio_set_input(aio, 0, NULL);
		}
		data.reasonCode = rv;
        // data.alt.pub.destinationName = command->details.pub.destinationName;
        // data.alt.pub.message.payload = command->details.pub.payload;
        // data.alt.pub.message.payloadlen = command->details.pub.payloadlen;
        // data.alt.pub.message.qos = command->details.pub.qos;
        // data.alt.pub.message.retained = command->details.pub.retained;
        // data.properties = command->properties;
		nng_log_debug("send_callback", "publish cb! msg %p data %p token %d", msg, data, data.token);
        (*(handle->publish.onSuccess5))(handle->publish.context, &data);
		nni_aio_set_prov_data(aio, NULL);
    } else if (rv != 0 && handle->publish.onFailure5) {
        MQTTAsync_failureData5 data = MQTTAsync_failureData5_initializer;
        data.token = handle->publish.token;
        data.code = rv;
        data.message = NULL;
        data.packet_type = PUBLISH;
        (*(handle->publish.onFailure5))(handle->publish.context, &data);
    } else if (rv != 0 && handle->publish.onFailure) {
        MQTTAsync_failureData data;
        data.token = handle->publish.token;
        data.code = rv;
        data.message = NULL;
        (*(handle->publish.onFailure))(handle->publish.context, &data);
    }
	if (msg == NULL) {
        nng_log_debug("send_callback", "no return msg", rv);
        nng_mtx_unlock(client->mtx);
        return;
    }
	switch (nng_mqtt_msg_get_packet_type(msg)) {
	case NNG_MQTT_PUBLISH:
        // nng_msg_free(msg);
        break;
	case NNG_MQTT_SUBACK:
		code = nng_mqtt_msg_get_suback_return_codes(msg, &count);
		uint16_t pid = nng_mqtt_msg_get_suback_packet_id(msg);
		nng_log_info("Send callback", "SUBACK count %d", count);
		for (int i = 0; i < (int)count; ++i) {
			nng_log_info("Topic return code", "[%d] ", code[i]);	
            if (code[i] <= 2 && handle->subscribe.onSuccess) {
                MQTTAsync_successData data;
                data.alt.qos = code[i];
                data.token = pid;
                (*(handle->subscribe.onSuccess))(handle->subscribe.context, &data);
            } else if (code[i] > 2 && handle->publish.onFailure) {
                MQTTAsync_failureData data;
                data.code = code[i];
                data.token = pid;
                (*(handle->subscribe.onFailure))(handle->subscribe.context, &data);
            }
			if (code[i] <= 2 && handle->subscribe.onSuccess5) {
				MQTTAsync_successData5 data;
				data.reasonCode = code[i];
				data.alt.sub.reasonCodeCount = count;
				data.alt.sub.reasonCodes = code;
				data.token = pid;
				data.properties = nng_mqtt_msg_get_suback_property(msg);
				(*(handle->subscribe.onSuccess5))(handle->subscribe.context, &data);
            } else if (code[i] > 2 && handle->publish.onFailure5) {
				MQTTAsync_failureData5 data = MQTTAsync_failureData5_initializer;
				data.token = pid;
				data.reasonCode = code[i];
				data.message = NULL;
				data.properties = nng_mqtt_msg_get_suback_property(msg);
				(*(handle->subscribe.onFailure5))(handle->subscribe.context, &data);
            }
        }
		break;
	case NNG_MQTT_UNSUBACK:
		code = nng_mqtt_msg_get_unsuback_return_codes(
		    msg, &count);
		printf("UNSUBACK reason codes are: ");
		for (int i = 0; i < (int)count; ++i)
			printf("[%d] ", code[i]);
		break;
	case NNG_MQTT_PUBACK:
		token = nng_mqtt_msg_get_puback_packet_id(msg);
		nng_log_info("TRANSPORT", "PUBACK of %d received",
				token);
        if (handle->dc)
            handle->dc(handle->dcContext, token);
		break;
	case NNG_MQTT_PUBCOMP:
        	token = nng_mqtt_msg_get_pubcomp_packet_id(msg);
        	nng_log_info("TRANSPORT", "PUBACK of %d received",
                	token);
        	if (handle->dc)
		    handle->dc(handle->dcContext, token);
		break;
	default:
		nng_log_debug("Send callback", "Sending in async way is done.\n");
		break;
	}
	nng_log_debug("Send callback", "cb ends, aio result %d \n", nng_aio_result(aio));
	nng_msg_free(msg);
	nng_mtx_unlock(client->mtx);
}

/**
 * ATTENTION: Forbidden direct touch with nng_mqtt_client
 *            if you decide to go with Paho Async
 * */
int
MQTTAsync_setCallbacks(MQTTAsync handle, void *context,
    MQTTAsync_connectionLost *cl, MQTTAsync_messageArrived *ma,
    MQTTAsync_deliveryComplete *dc)
{
	int         rc = MQTTASYNC_SUCCESS;
	MQTTAsyncs *m  = handle;

	if (m == NULL || ma == NULL || m->nanosdk_client != NULL)
		rc = MQTTASYNC_FAILURE;
	else {
		m->clContext = m->maContext = m->dcContext = context;
		m->cl                                      = cl;
		m->ma                                      = ma;
		m->dc                                      = dc;
		nng_mqtt_client *client = nng_mqtt_paho_client_alloc(
		    *m->sock, &send_callback, &recv_callback, m);
		m->nanosdk_client = client;
		nng_log_debug("set callback done",
		    "disconnected cb %p, msg arrived cb %p delivery complete "
		    "cb %p",
		    m->cl, m->ma, m->dc);
	}

	return rc;
}

int
MQTTAsync_createWithOptions(MQTTAsync *handle, const char *serverURI,
    const char *clientId, int persistence_type, void *persistence_context,
    MQTTAsync_createOptions *options)
{
	int         rc = MQTTASYNC_SUCCESS;
	MQTTAsyncs *m;
	bool        is_uds = false;
	if (handle == NULL || serverURI == NULL || clientId == NULL) {
		rc = MQTTASYNC_NULL_PARAMETER;
		goto exit;
	}
	*handle = NULL;

	if (!UTF8_validateString(clientId))
	{
		rc = MQTTASYNC_BAD_UTF8_STRING;
		goto exit;
	}

	if (strlen(clientId) == 0 &&
	    persistence_type == MQTTCLIENT_PERSISTENCE_DEFAULT) {
		rc = MQTTASYNC_PERSISTENCE_ERROR;
		goto exit;
	}
	if (persistence_type != MQTTCLIENT_PERSISTENCE_NONE) {
		rc = MQTTASYNC_PERSISTENCE_ERROR;
		goto exit;
	}

#if defined(NNG_PLATFORM_POSIX) && defined(NNG_TRANSPORT_IPC) && \
    defined(NNG_TRANSPORT_MQTT_TCP)
	is_uds = strncmp(URI_UDS, serverURI, strlen(URI_UDS)) == 0;
#endif
	if (strstr(serverURI, "://") != NULL && !is_uds) {
		if (strncmp(URI_TCP, serverURI, strlen(URI_TCP)) != 0
#ifdef NNG_TLS_OPENSSL
		    && strncmp(URI_SSL, serverURI, strlen(URI_SSL)) != 0
#endif
		) {
			rc = MQTTASYNC_BAD_PROTOCOL;
			goto exit;
		}
	}
	if (options &&
	    (strncmp(options->struct_id, "MQCO", 4) != 0 ||
	        options->struct_version < 0 || options->struct_version > 2)) {
		rc = MQTTASYNC_BAD_STRUCTURE;
		goto exit;
	}
    if (options &&
        options->MQTTVersion > MQTTVERSION_5)
	{
		rc = MQTTASYNC_WRONG_MQTT_VERSION;
		goto exit;
	}
	if ((m = nni_zalloc(sizeof(*m))) == NULL) {
		return MQTTASYNC_FAILURE;
	}
	m->is_uds = is_uds;
	m->MQTTVersion = options ? options->MQTTVersion : MQTTVERSION_3_1_1;
	m->sock = nng_alloc(sizeof(nng_socket));
	if (m->sock == NULL ||
	    (m->MQTTVersion >= MQTTVERSION_5 ? nng_mqttv5_client_open(m->sock)
	                                     : nng_mqtt_client_open(m->sock)) != 0) {
		nng_free(m->sock, sizeof(nng_socket));
		nng_free(m, sizeof(*m));
		return MQTTASYNC_FAILURE;
	}
	*handle = m;
	m->dialer = nng_alloc(sizeof(nng_dialer));
	m->clientId = nni_strdup(clientId);
	if (m->dialer == NULL || m->clientId == NULL ||
	    nng_dialer_create(m->dialer, *m->sock, serverURI) != 0) {
		nng_log_warn("dialer", "Dialer init failed!");
		MQTTAsync_destroy(handle);
		return MQTTASYNC_FAILURE;
	}
	nng_log_debug("MQTTAsync_createWithOptions", "dialer created!");

exit:
	return rc;
}

int
MQTTAsync_create(MQTTAsync *handle, const char *serverURI,
    const char *clientId, int persistence_type, void *persistence_context)
{
	// MQTTAsync_init_rand();

	return MQTTAsync_createWithOptions(handle, serverURI, clientId,
	    persistence_type, persistence_context, NULL);
}

static void
connect_cb(nng_pipe p, nng_pipe_ev ev, void *arg)
{
    MQTTAsyncs *m = arg;
	int reason;
	// get connect reason
	nng_pipe_get_int(p, NNG_OPT_MQTT_CONNECT_REASON, &reason);
	// get property for MQTT V5
	// property *prop;
	// nng_pipe_get_ptr(p, NNG_OPT_MQTT_CONNECT_PROPERTY, &prop);
    nng_log_warn("NanoSDK-Internal!", "Pipe is Connected");
    if (reason == MQTTREASONCODE_SUCCESS) {
        m->shouldBeConnected = 1;
        if (m->connect.onSuccess) {
            MQTTAsync_successData data;
            memset(&data, '\0', sizeof(data));
            if ((m->serverURIcount > 0) && (m->connect.details.conn.currentURI < m->serverURIcount))
                data.alt.connect.serverURI = m->serverURIs[m->connect.details.conn.currentURI];
            else
                data.alt.connect.serverURI = m->serverURI;
            data.alt.connect.MQTTVersion = m->connect.details.conn.MQTTVersion;
            // data.alt.connect.sessionPresent = sessionPresent;
            (*(m->connect.onSuccess))(m->connect.context, &data);
            /* Null out callback pointers so they aren't accidentally called again */
            m->connect.onSuccess = NULL;
            m->connect.onFailure = NULL;
        } else if (m->connect.onSuccess5) {
            MQTTAsync_successData5 data = MQTTAsync_successData5_initializer;
            if (m->serverURIcount > 0)
                data.alt.connect.serverURI = m->serverURIs[m->connect.details.conn.currentURI];
            else
                data.alt.connect.serverURI = m->serverURI;
            data.alt.connect.MQTTVersion = m->connect.details.conn.MQTTVersion;
            data.reasonCode = reason;
            // data.alt.connect.sessionPresent = sessionPresent;
            // data.properties = connack->properties;
            // data.reasonCode = connack->rc;
            (*(m->connect.onSuccess5))(m->connect.context, &data);
            /* Null out callback pointers so they aren't accidentally called again */
            m->connect.onSuccess5 = NULL;
            m->connect.onFailure5 = NULL;
        }
        if (m->connected) {
            (*(m->connected))(m->connected_context, "MQTTREASONCODE_SUCCESS");
        }
    } else {
        // TODO test
        if (m->connect.onFailure)
		{
			MQTTAsync_failureData data;
			data.token = 0;
			data.code = reason;
			data.message = NULL;
			nng_log_info("CONNECT", "Calling connect failure for client");
			(*(m->connect.onFailure))(m->connect.context, &data);
			/* Null out callback pointers so they aren't accidentally called again */
			m->connect.onFailure = NULL;
			m->connect.onSuccess = NULL;
		}
		else if (m->connect.onFailure5)
		{
			MQTTAsync_failureData5 data = MQTTAsync_failureData5_initializer;
			data.token = 0;
			data.code = reason;
			data.message = NULL;
			nng_log_info("CONNECT", "Calling connect failure for client");
            (*(m->connect.onFailure5))(m->connect.context, &data);
			/* Null out callback pointers so they aren't accidentally called again */
			m->connect.onFailure5 = NULL;
			m->connect.onSuccess5 = NULL;
		}
    }
}

static char disconnected_cause[16];

static void
disconnect_cb(nng_pipe p, nng_pipe_ev ev, void *arg)
{
	(void) ev;
    MQTTAsyncs *m = arg;
	int reason = 0;
	// get connect reason
	nng_pipe_get_int(p, NNG_OPT_MQTT_DISCONNECT_REASON, &reason);
	// property *prop;
	// nng_pipe_get_ptr(p, NNG_OPT_MQTT_DISCONNECT_PROPERTY, &prop);
	// nng_socket_get?
	nng_log_warn("NANO-PAHO-DISCONNECT-CB", "disconnected! RC [%d]", reason);
    m->shouldBeConnected = 0;
	sprintf(disconnected_cause, "%d", reason);
    if (m->cl)
    {
        m->cl(m->clContext, disconnected_cause);
    }
}

int MQTTAsync_connect(MQTTAsync handle, const MQTTAsync_connectOptions *options)
{
	if (handle == NULL || options == NULL) {
		return MQTTASYNC_NULL_PARAMETER;
	}
#ifndef NNG_SUPP_ZSTD
	if (options->is_payload_zstd) {
		return MQTTASYNC_BAD_MQTT_OPTION;
	}
#endif
#ifndef SUPP_SCRAM
	if (options->scram) {
		return MQTTASYNC_BAD_MQTT_OPTION;
	}
#endif
    int rv = 0;
    int rc = MQTTASYNC_SUCCESS;
	MQTTAsyncs *m = handle;
	// Never silently ignore a requested TLS configuration on a plain UDS.
	if (m->is_uds && options->struct_version != 0 && options->ssl != NULL) {
		return MQTTASYNC_BAD_MQTT_OPTION;
	}
    nng_socket *sock = m->sock;
    nng_dialer *dialer = m->dialer;
#ifdef NNG_SUPP_TLS
	nng_tls_config *tls_cfg = NULL;
#endif
    m->is_payload_zstd = options->is_payload_zstd;

    // create a CONNECT message
	/* CONNECT */
	nng_log_info("MQTTAsync_connect NW", "start async connect!");
	nng_msg *connmsg = NULL;
    nng_dialer_get_ptr(*dialer, NNG_OPT_MQTT_CONNMSG, (void **)&connmsg);
    if (connmsg != NULL) {
        nng_log_warn("MQTTAsync_connect", "Auto reconnect is enalbed by default!");
        return MQTTASYNC_FAILURE;
    }
	nng_mqtt_msg_alloc(&connmsg, 0);
	nng_mqtt_msg_set_packet_type(connmsg, NNG_MQTT_CONNECT);
	if (strncmp(options->struct_id, "MQTC", 4) != 0 || options->struct_version < 0 || options->struct_version > 8)
	{
		rc = MQTTASYNC_BAD_STRUCTURE;
		goto exit;
	}
#ifdef NNG_TLS_OPENSSL
	if (m->ssl && options->ssl == NULL)
	{
		rc = MQTTASYNC_NULL_PARAMETER;
		goto exit;
	}
#endif
	if (options->MQTTVersion >= MQTTVERSION_5)
		nng_mqtt_msg_set_connect_proto_version(
		    connmsg, MQTT_PROTOCOL_VERSION_v5);
	else
		nng_mqtt_msg_set_connect_proto_version(
		    connmsg, MQTT_PROTOCOL_VERSION_v311);
    if (options->keepAliveInterval < 0 || options->keepAliveInterval > 0xFFFF) {
        goto exit;
    }
    if (options->keepAliveInterval >= 0) {
	    nng_mqtt_msg_set_connect_keep_alive(connmsg, (uint16_t) options->keepAliveInterval);
	    nng_duration keepaliveInterval = options->keepAliveInterval * 1000;
	    nng_socket_set_ms(*m->sock, NNG_OPT_MQTT_KEEPALIVE_INTERVAL, keepaliveInterval);
    }

    if (!options->scram && options->username)
	    nng_mqtt_msg_set_connect_user_name(connmsg, options->username);
	else if (options->scram && options->username) {
		nng_dialer_set_string(*dialer, NNG_OPT_MQTT_SCRAM_USERNAME, options->username);
	}
	if (!options->scram && options->password)
        nng_mqtt_msg_set_connect_password(connmsg, options->password);
	else if (options->scram && options->password) {
		nng_dialer_set_string(*dialer, NNG_OPT_MQTT_SCRAM_PASSWORD, options->password);
	}
	else if (options->struct_version >= 5 && options->binarypwd.data) {
        char *passwd = nni_zalloc(options->binarypwd.len + 1);
        memcpy((void *)passwd, options->binarypwd.data, options->binarypwd.len);
		nng_mqtt_msg_set_connect_password(connmsg, passwd);
        nni_free(passwd, options->binarypwd.len + 1);
	}
    if (options->retryInterval > 0) {
        nng_duration retryInterval = options->retryInterval * 1000;
        nng_socket_set_ms(*m->sock, NNG_OPT_MQTT_RETRY_INTERVAL, retryInterval);
    }
    if (m->clientId) {
        nng_mqtt_msg_set_connect_client_id(connmsg, m->clientId);
    }

	if (options->will) /* check validity of will options structure */
	{
		if (strncmp(options->will->struct_id, "MQTW", 4) != 0 || (options->will->struct_version != 0 && options->will->struct_version != 1))
		{
			rc = MQTTASYNC_BAD_STRUCTURE;
			goto exit;
		}
		if (options->will->qos < 0 || options->will->qos > 2)
		{
			rc = MQTTASYNC_BAD_QOS;
			goto exit;
		}
		if (options->will->topicName == NULL)
		{
			rc = MQTTASYNC_NULL_PARAMETER;
			goto exit;
		}
		else if (strlen(options->will->topicName) == 0)
		{
			rc = MQTTASYNC_0_LEN_WILL_TOPIC;
			goto exit;
		}
	}
	if (options->struct_version != 0 && options->ssl) /* check validity of SSL options structure */
	{
		if (strncmp(options->ssl->struct_id, "MQTS", 4) != 0 || options->ssl->struct_version < 0 || options->ssl->struct_version > 5)
		{
			rc = MQTTASYNC_BAD_STRUCTURE;
			goto exit;
		}
	}
	if (options->MQTTVersion >= MQTTVERSION_5 && options->struct_version < 6)
	{
		rc = MQTTASYNC_BAD_STRUCTURE;
		goto exit;
	}
	if (options->MQTTVersion < MQTTVERSION_5 && options->struct_version >= 6)
	{
		if (options->cleanstart != 0 || options->onFailure5 || options->onSuccess5 ||
			options->connectProperties || options->willProperties)
		{
			rc = MQTTASYNC_BAD_MQTT_OPTION;
			goto exit;
		}
	}

	m->connect.onSuccess = options->onSuccess;
	m->connect.onFailure = options->onFailure;
	if (options->struct_version >= 6)
	{
		m->connect.onSuccess5 = options->onSuccess5;
		m->connect.onFailure5 = options->onFailure5;
	}
	m->connect.context = options->context;  // We need to convey async handle to next cb
    m->connect.context = m;
	m->connectTimeout = options->connectTimeout;

    nng_mqtt_msg_set_connect_clean_session(connmsg, options->cleansession);
	nng_log_debug("MQTTAsync_connect", "setting clean session %d", options->cleansession);

	if (options->maxInflight > 0) {
        nni_lmq_resize((nni_lmq *)m->nanosdk_client->msgq, (size_t)options->maxInflight);
    }
	if (options->struct_version >= 4)
	{
        nng_duration duration = (nng_duration) options->maxRetryInterval * 1000;
	    nng_dialer_set(*m->dialer, NNG_OPT_MQTT_RECONNECT_BACKOFF_MAX, &duration, sizeof(nng_duration));
	}
	if (options->struct_version >= 8)
	{
		if (options->httpProxy || options->httpsProxy)
            nng_log_warn("we dont support paho http proxy!", "");
	}

    if (options->will && (options->will->struct_version == 0 || options->will->struct_version == 1)) {
		if (options->will->message || (options->will->struct_version == 1 && options->will->payload.data)) {
			if (options->will->struct_version == 1 && options->will->payload.data)
			{
                nng_mqtt_msg_set_connect_will_msg(
	                connmsg, (uint8_t *)options->will->payload.data, (uint32_t)options->will->payload.len);
			} else {
				nng_mqtt_msg_set_connect_will_msg(
	                connmsg, (uint8_t *)options->will->message, strlen(options->will->message));
			}
            nng_mqtt_msg_set_connect_will_topic(connmsg, options->will->topicName);
            nng_mqtt_msg_set_connect_will_qos(connmsg, options->will->qos);
            bool retained = options->will->retained == 1 ? true : false;
            nng_mqtt_msg_set_connect_will_retain(connmsg, retained);
		} else {
			// no will msg is set
		}
	}
    if (options->scram) {
        if (m->MQTTVersion >= MQTTVERSION_5) {
            // Enable scram by default if use MQTT V5
            bool enable_scram = true;
            nng_dialer_set(*m->dialer, NNG_OPT_MQTT_ENABLE_SCRAM, &enable_scram, sizeof(bool));
			nng_log_debug("MQTTAsync_connect", "SCRAM enabled %d", options->scram);
		} else {
            rc = MQTTASYNC_BAD_PROTOCOL;
            nng_log_warn("Protocol Init Error", "Set Scram in MQTT v4");
			goto exit;
        }
    } else {
		nng_log_debug("MQTTAsync_connect", "SCRAM disabled %d", options->scram);
	}
#ifdef NNG_SUPP_TLS
    if (options->struct_version != 0 && options->ssl) {
        nng_tls_mode mode = options->ssl->is_GMNW ? NNG_TLS_MODE_CLIENT_GM_NW : NNG_TLS_MODE_CLIENT;
        if ((rv = nng_tls_config_alloc(&tls_cfg, mode)) != 0) {
            rc = PAHO_MEMORY_ERROR;
			nng_log_warn("MQTTAsync_connect", "Mem insufficient!");
			goto exit;
        }
		if (options->ssl->is_GMNW) {
#ifdef NNG_TLS_OPENSSL_HAVE_GM_NW
			// CA CERT
			if ((rv = nng_tls_config_ca_chain(tls_cfg, m->ca, NULL)) != 0) {
				rc = MQTTASYNC_FAILURE;
				nng_log_warn("SSL Init Error", "nng_tls_config_ca_chain set CA Cert %d", rv);
				goto exit;
			}
			char *pass[2] = { NULL };
			nng_tls_config_auth_mode(tls_cfg, NNG_TLS_AUTH_MODE_REQUIRED);
			if ((rv = nng_tls_config_own_cert(tls_cfg, m->cert, m->key, (char *)pass)) != 0) {
				rc = MQTTASYNC_FAILURE;
				nng_log_warn("TLS Init Error", "nng_tls_config_own_cert rv %d", rv);
				goto exit;
			}
#else
			nng_log_warn("TLS Init Warn", "Please compile with GM when is_GMNW=true");
#endif
		} else {
			// STD TLS or GM TLS
	        // CA Chain
			if (options->ssl->trustStore) {
				if (file_load_data(options->ssl->trustStore, (void **) &m->ca) == 0) {
					goto exit;
				}
				if ((rv = nng_tls_config_ca_chain(tls_cfg, m->ca, NULL)) != 0) {
					rc = MQTTASYNC_FAILURE;
					nng_log_warn("SSL Init Error", "nng_tls_config_ca_chain set CA Cert %d", rv);
					goto exit;
				}
			}
			if (options->ssl->enableServerCertAuth == 1 &&
					options->ssl->keyStore && options->ssl->privateKey) {
				char *pass[2];
				// pass[0] = options->ssl->keyStore;
				// pass[1] = options->ssl->privateKey;
				if (file_load_data(options->ssl->keyStore, (void **) &m->cert) == 0)
					goto exit;
				if (file_load_data(options->ssl->privateKey, (void **) &m->key) == 0)
					goto exit;
#if defined(NNG_TLS_OPENSSL_HAVE_GM) && !defined(NNG_TLS_OPENSSL_HAVE_GM_NW)
				if(options->ssl->privateKeyPassword) {
					nng_log_warn("TLS Init Error", "KeyPassword is not compatible with TASSL");
					rc = MQTTASYNC_FAILURE;
					goto exit;
				} else if (options->ssl->dkeyStore && options->ssl->dprivateKey) {
					pass[0] = options->ssl->dkeyStore;
					pass[1] = options->ssl->dprivateKey;
				}
#endif
				nng_tls_config_auth_mode(tls_cfg, NNG_TLS_AUTH_MODE_REQUIRED);
				if ((rv = nng_tls_config_own_cert(tls_cfg, m->cert, m->key, (char *)pass)) != 0) {
					rc = MQTTASYNC_FAILURE;
					nng_log_warn("TLS Init Error", "nng_tls_config_own_cert rv %d", rv);
					goto exit;
				}
			} else if (options->ssl->enableServerCertAuth == 1) {
				nng_log_warn("TLS Init Error", "Enable TLS but no client cert & key");
				rc = MQTTASYNC_FAILURE;
				goto exit;
			} else {
				nng_tls_config_auth_mode(tls_cfg, NNG_TLS_AUTH_MODE_NONE);
			}
		}

        rv = nng_dialer_set_ptr(*m->dialer, NNG_OPT_TLS_CONFIG, tls_cfg);
        nng_tls_config_free(tls_cfg);
	}
#else // NNG_SUPP_TLS
	if (options->struct_version != 0 && options->ssl)
	{
		rc = MQTTASYNC_SSL_NOT_SUPPORTED;
		goto exit;
	}
#endif // NNG_SUPP_TLS

	if (m->MQTTVersion >= MQTTVERSION_5) {

		if (m->willProps) {
			// transfer paho property to NanoSDK property
			property *will_plist =
			    MQTTProperties_to_property_list(m->willProps);
			if (will_plist) {
				nng_mqtt_msg_set_connect_will_property(
				    connmsg, will_plist);
			}
			MQTTProperties_free(m->willProps);
			nni_free(m->willProps, sizeof(m->willProps));
			m->willProps = NULL;
		}

		property *conn_plist = NULL;

		if (m->connectProps) {
			if (m->MQTTVersion >= MQTTVERSION_5) {
				// transfer paho property to NanoSDK property
				 conn_plist =
				    MQTTProperties_to_property_list(
				        m->connectProps);
				if (conn_plist) {
					// set connect property
					nng_mqtt_msg_set_connect_property(
					    connmsg, conn_plist);
				}
			}

			MQTTProperties_free(m->connectProps);
			nni_free(m->connectProps, sizeof(m->connectProps));
			m->connectProps = NULL;
		}
		if (m->is_payload_zstd) {
			if (conn_plist == NULL) {
				conn_plist = mqtt_property_alloc();
			}
			const char *p1k = "Payload-Compression";
			const char *p1v = "zstd";
			property   *p1 =
			    mqtt_property_set_value_strpair(USER_PROPERTY, p1k,
			        strlen(p1k), p1v, strlen(p1v), true);
			mqtt_property_append(conn_plist, p1);
		}

		if (conn_plist) {
			// set connect property
			nng_mqtt_msg_set_connect_property(connmsg, conn_plist);
		}

	}
    // property * p = mqtt_property_alloc();
	// property *p1 = mqtt_property_set_value_u32(MAXIMUM_PACKET_SIZE, 120);
	// property *p2 = mqtt_property_set_value_u16(TOPIC_ALIAS_MAXIMUM, 65535);
	// mqtt_property_append(p, p1);
	// mqtt_property_append(p, p2);
	// nng_mqtt_msg_set_connect_property(connmsg, p);

	// property *will_prop = mqtt_property_alloc();
	// property *will_up   = mqtt_property_set_value_strpair(USER_PROPERTY,
    //         "user", strlen("user"), "pass", strlen("pass"), true);
	// mqtt_property_append(will_prop, will_up);
	// nng_mqtt_msg_set_connect_will_property(connmsg, will_prop);
	nng_mqtt_set_connect_cb(*sock, connect_cb, m);
	nng_mqtt_set_disconnect_cb(*sock, disconnect_cb, m);
    if (m->MQTTVersion >= MQTTVERSION_5) {
        nng_mqttv5_msg_encode(connmsg);
    } else {
        nng_mqtt_msg_encode(connmsg);
	}

	if (nng_dialer_set_ptr(*dialer, NNG_OPT_MQTT_CONNMSG, connmsg) != 0) {
        nng_log_warn("nng_dialer_set_ptr", "set CONNECT in Async connect failed, \
			possibly due to unwanted reconnect action");
        rc = MQTTASYNC_FAILURE;
        goto exit;
    }
	if (options->reconnectCallback)
		nng_dialer_set_ptr(*dialer, NNG_OPT_MQTT_RECONNECT_CALLBACK, options->reconnectCallback);
	nng_dialer_start(*dialer, NNG_FLAG_NONBLOCK);
    return rc;
exit:
#ifdef NNG_SUPP_TLS
    if (tls_cfg != NULL)
        nng_tls_config_free(tls_cfg);
#endif
    if (m->MQTTVersion >= MQTTVERSION_5)
        nng_mqttv5_msg_encode(connmsg);
    else
        nng_mqtt_msg_encode(connmsg);
    nng_msg_free(connmsg);
	return rc;
}

int MQTTAsync_subscribeMany(MQTTAsync handle, int count, char *const *topic, const int *qos, MQTTAsync_responseOptions *response)
{
	MQTTAsyncs *m = handle;
    nng_mqtt_client *client = m->nanosdk_client;

	property *plist_plist = NULL;

	int i = 0;
	int rc = MQTTASYNC_SUCCESS;

    if (count ==0 || topic == NULL) {
        return MQTTASYNC_FAILURE;
    }
    if (m->MQTTVersion >= MQTTVERSION_5 && count > 1 && (count != response->subscribeOptionsCount && response->subscribeOptionsCount != 0))
		rc = MQTTASYNC_BAD_MQTT_OPTION;
	else if (response)
	{
		if (m->MQTTVersion >= MQTTVERSION_5)
		{
			if (response->struct_version == 0 || response->onFailure || response->onSuccess)
				rc = MQTTASYNC_BAD_MQTT_OPTION;
		}
		else if (m->MQTTVersion < MQTTVERSION_5)
		{
			if (response->struct_version >= 1 &&
			    (response->onFailure5 || response->onSuccess5))
				rc = MQTTASYNC_BAD_MQTT_OPTION;
		}
	}
	if (rc != MQTTASYNC_SUCCESS)
		return rc;

	nng_mtx_lock(client->mtx);
	nng_mqtt_topic_qos *topic_qos =
	    nng_mqtt_topic_qos_array_create((size_t) count);
	for (size_t i = 0; i < (size_t) count; ++i) {
		nng_mqtt_topic_qos_array_set(
		    topic_qos, i, topic[i], strlen(topic[i]), qos[i], 1, 1, 0);
		nng_log_info("Performing subscription",
		    "client subscribed topic %s (qos %d rap %d rh %d).",
		    topic[i], qos[i], 1, 1);
	}

	if (response) {
		m->subscribe.onSuccess  = response->onSuccess;
		m->subscribe.onFailure  = response->onFailure;
		m->subscribe.onSuccess5 = response->onSuccess5;
		m->subscribe.onFailure5 = response->onFailure5;
		m->subscribe.context    = response->context;
		m->subscribe.properties = response->properties;
		response->token         = m->subscribe.token; // msg id
		if (m->MQTTVersion >= MQTTVERSION_5) {
			// transfer paho property to NanoSDK property
			plist_plist = MQTTProperties_to_property_list(
			    &m->subscribe.properties);
			MQTTProperties_free(&m->subscribe.properties);
		}
	}
	nng_mqtt_subscribe_async(client, topic_qos, count, plist_plist);
    nng_mqtt_topic_qos_array_free(topic_qos, count);
	nng_mtx_unlock(client->mtx);
	return rc;
}

int MQTTAsync_subscribe(MQTTAsync handle, const char *topic, int qos, MQTTAsync_responseOptions *response)
{
	int rc = 0;
	rc = MQTTAsync_subscribeMany(handle, 1, (char *const *)(&topic), &qos, response);
	return rc;
}

int MQTTAsync_setConnected(MQTTAsync handle, void *context, MQTTAsync_connected *connected)
{
	int rc = MQTTASYNC_SUCCESS;
	MQTTAsyncs *m = handle;

	if (m == NULL)
		rc = MQTTASYNC_FAILURE;
	else
	{
        if (context == NULL)
            m->connected_context = m;
        else
		    m->connected_context = context;
		m->connected = connected;
	}

	return rc;
}

int MQTTAsync_unsubscribeMany(MQTTAsync handle, int count, char *const *topic, MQTTAsync_responseOptions *response)
{
    return MQTTASYNC_FAILURE;
}


int MQTTAsync_send(MQTTAsync handle, const char *destinationName,
		int payloadlen, const void *payload, int qos, int retained,
		bool is_payload_zstd, MQTTAsync_responseOptions *response)
{
	int rc = MQTTASYNC_SUCCESS;
	MQTTAsyncs *m = handle;
	nng_mqtt_client *client = NULL;

	if (m == NULL) {
		nng_log_warn("Paho", "NULL handle & Context!");
		return MQTTASYNC_FAILURE;
	}
	client = m->nanosdk_client;
#ifndef NNG_SUPP_ZSTD
	if (is_payload_zstd) {
		return MQTTASYNC_BAD_MQTT_OPTION;
	}
#endif

	if (!UTF8_validateString(destinationName))
		rc = MQTTASYNC_BAD_UTF8_STRING;
	else if (qos < 0 || qos > 2)
		rc = MQTTASYNC_BAD_QOS;

	if (response)
	{
		if (m->MQTTVersion >= MQTTVERSION_5)
		{
			if (response->struct_version == 0 || response->onFailure || response->onSuccess)
				rc = MQTTASYNC_BAD_MQTT_OPTION;
		}
		else if (m->MQTTVersion < MQTTVERSION_5)
		{
			if (response->struct_version >= 1 && (response->onFailure5 || response->onSuccess5))
				rc = MQTTASYNC_BAD_MQTT_OPTION;
		}
	}
    if (response) {
		m->publish.onSuccess = response->onSuccess;
		m->publish.onFailure = response->onFailure;
		m->publish.onSuccess5 = response->onSuccess5;
		m->publish.onFailure5 = response->onFailure5;
		m->publish.context = response->context;
		m->publish.token = response->token;
		m->publish.properties = response->properties;
		nng_log_debug("MQTTAsync_send", "set Publish token to %d with %p", response->token, m->publish);
	}

	if (rc != MQTTASYNC_SUCCESS)
		goto exit;

	nng_mtx_lock(client->mtx);
    nng_msg *pubmsg;
	nng_mqtt_msg_alloc(&pubmsg, 0);
	nng_mqtt_msg_set_packet_type(pubmsg, NNG_MQTT_PUBLISH);
	nng_mqtt_msg_set_publish_dup(pubmsg, 0);
	nng_mqtt_msg_set_publish_qos(pubmsg, qos);
	nng_mqtt_msg_set_publish_retain(pubmsg, retained);

	property *plist_plist = NULL;

	if (m->MQTTVersion >= MQTTVERSION_5) {
		// transfer paho property to NanoSDK property
		plist_plist =
		    MQTTProperties_to_property_list(&m->publish.properties);
		// free paho property after transfer
		MQTTProperties_free(&m->publish.properties);
	}

#ifdef NNG_SUPP_ZSTD
	if (is_payload_zstd) {
		size_t bound = ZSTD_compressBound(payloadlen + 1);
		void* compressed = nng_alloc(bound);
		size_t c_size = ZSTD_compress(compressed, bound, payload, payloadlen, 3);
		if (ZSTD_isError(c_size)) {
			nng_log_warn("MQTTAsync_send", "ZSTD compress failed! Send original payload. %d", c_size);
			nng_mqtt_msg_set_publish_payload(
					pubmsg, (uint8_t *) payload, payloadlen);
		} else {
			// compressed succeeded
			nng_mqtt_msg_set_publish_payload(
					pubmsg, (uint8_t *) compressed, c_size);

			if (plist_plist == NULL) {
				plist_plist = mqtt_property_alloc();
			}
			const char *p1k = "Payload-Compression";
			const char *p1v = "zstd";
			property *p1 = mqtt_property_set_value_strpair(USER_PROPERTY,
					p1k, strlen(p1k), p1v, strlen(p1v), true);
			mqtt_property_append(plist_plist, p1);
		}
		nng_free(compressed, bound);
	} else
#endif
	{
		nng_mqtt_msg_set_publish_payload(
				pubmsg, (uint8_t *) payload, payloadlen);
	}

	if (plist_plist) {
		nng_mqtt_msg_set_publish_property(pubmsg, plist_plist);
	}

	nng_mqtt_msg_set_publish_topic(pubmsg, destinationName);
	// -2 MQTTASYNC_PERSISTENCE_ERROR : msg enqueue, send later
	// -4 MQTTASYNC_MAX_MESSAGES_INFLIGHT : lmq full msg dropped
	if (response != NULL) {
		nni_msg_set_pipe(pubmsg, m->publish.token); // no specific pipe
	}
    rc = nng_mqtt_publish_async(client, pubmsg);
	nng_mtx_unlock(client->mtx);
exit:
	return rc;
}

int MQTTAsync_sendMessage(MQTTAsync handle, const char *destinationName, const MQTTAsync_message *message,
						  MQTTAsync_responseOptions *response)
{
	int rc = MQTTASYNC_SUCCESS;
	MQTTAsyncs *m = handle;

	if (message == NULL)
	{
		rc = MQTTASYNC_NULL_PARAMETER;
		nng_log_warn("MQTTAsync_sendMessage",
			"NULL msg detected!");
		goto exit;
	}
	if (strncmp(message->struct_id, "MQTM", 4) != 0 ||
		(message->struct_version != 0 && message->struct_version != 1))
	{
		rc = MQTTASYNC_BAD_STRUCTURE;
		goto exit;
	}

	if (m->MQTTVersion >= MQTTVERSION_5 && response)
		response->properties = message->properties;

	rc = MQTTAsync_send(handle, destinationName, message->payloadlen, message->payload,
						message->qos, message->retained,
						message->is_payload_zstd, response);
exit:
	return rc;
}

int MQTTAsync_disconnect(MQTTAsync handle, const MQTTAsync_disconnectOptions *options)
{
    MQTTAsyncs *m = handle;
	int rc = MQTTASYNC_SUCCESS;

	if (options != NULL && (strncmp(options->struct_id, "MQTD", 4) != 0 || options->struct_version < 0 || options->struct_version > 1))
		return MQTTASYNC_BAD_STRUCTURE;
	if (m == NULL)
	{
		return MQTTASYNC_FAILURE;
	}
    if (m->shouldBeConnected == 0)
	{
		return MQTTASYNC_DISCONNECTED;
	}
    if (options)
	{
		m->disconnect.onSuccess = options->onSuccess;
		m->disconnect.onFailure = options->onFailure;
		m->disconnect.onSuccess5 = options->onSuccess5;
		m->disconnect.onFailure5 = options->onFailure5;
		m->disconnect.context = options->context;
		m->disconnect.details.dis.timeout = options->timeout;
		if (m->MQTTVersion >= MQTTVERSION_5 && options->struct_version >= 1)
		{
            nng_log_warn("Paho", "Disconnect property with PAHO API is not support");
			// dis->command.properties = MQTTProperties_copy(&options->properties);
			// dis->command.details.dis.reasonCode = options->reasonCode;
		}
	}
	m->disconnect.type = DISCONNECT;
	m->disconnect.details.dis.internal = 0; // ???
    // TODO clone disconnect msg to support on disconnect
    nng_mqtt_disconnect(m->sock, options->reasonCode, NULL);
    m->shouldBeConnected = 0;
    return rc;
}

void MQTTAsync_destroy(MQTTAsync *handle)
{
	if (handle == NULL || *handle == NULL) {
		return;
	}
	MQTTAsyncs *m = *handle;
	*handle = NULL;
    nng_socket *sock = m->sock;
    if (m->shouldBeConnected == 1)
        nng_mqtt_disconnect(m->sock, MQTTREASONCODE_NORMAL_DISCONNECTION, NULL);
    nng_close(*sock);
    // free objects
    nng_mqtt_client_free(m->nanosdk_client, true);
    nng_free(m->sock, sizeof(nng_socket));
    m->sock = NULL;
    nng_free(m->dialer, sizeof(nng_dialer));
    m->dialer = NULL;
    if (m->ca)
        nng_free(m->ca, strlen(m->ca));
    if (m->cert)
        nng_free(m->cert, strlen(m->cert));
    if (m->key) {
        nng_free(m->key, strlen(m->key));
	}
	if (m->clientId) {
		nng_free(m->clientId, strlen(m->clientId));
	}
    nng_free(m, sizeof(MQTTAsyncs));
}

/*
if (prop->value.integer4 >= 0 && prop->value.integer4 <= 127)
  len = 1;
else if (prop->value.integer4 >= 128 && prop->value.integer4 <= 16383)
  len = 2;
else if (prop->value.integer4 >= 16384 && prop->value.integer4 < 2097151)
  len = 3;
else if (prop->value.integer4 >= 2097152 && prop->value.integer4 < 268435455)
  len = 4;
*/
int
MQTTPacket_VBIlen(int rem_len)
{
	int rc = 0;

	if (rem_len < 128)
		rc = 1;
	else if (rem_len < 16384)
		rc = 2;
	else if (rem_len < 2097152)
		rc = 3;
	else
		rc = 4;
	return rc;
}

static property *
MQTTProperties_to_property_list(const MQTTProperties *props)
{
	property *plist = NULL;

	if (props == NULL || props->array == NULL || props->count <= 0)
		return NULL;

	plist = mqtt_property_alloc();
	if (plist == NULL)
		return NULL;

	for (int i = 0; i < props->count; i++) {
		const MQTTProperty *src = &props->array[i];
		property           *dst = NULL;
		int type = MQTTProperty_getType(src->identifier);

		switch (type) {
		case MQTTPROPERTY_TYPE_BYTE:
			dst = mqtt_property_set_value_u8(
			    (uint8_t) src->identifier,
			    (uint8_t) src->value.byte);
			break;
		case MQTTPROPERTY_TYPE_TWO_BYTE_INTEGER:
			dst = mqtt_property_set_value_u16(
			    (uint8_t) src->identifier,
			    (uint16_t) src->value.integer2);
			break;
		case MQTTPROPERTY_TYPE_FOUR_BYTE_INTEGER:
		case MQTTPROPERTY_TYPE_VARIABLE_BYTE_INTEGER:
			dst = mqtt_property_set_value_u32(
			    (uint8_t) src->identifier,
			    (uint32_t) src->value.integer4);
			break;
		case MQTTPROPERTY_TYPE_BINARY_DATA:
			dst = mqtt_property_set_value_binary(
			    (uint8_t) src->identifier,
			    (uint8_t *) src->value.data.data,
			    (uint32_t) src->value.data.len, true);
			break;
		case MQTTPROPERTY_TYPE_UTF_8_ENCODED_STRING:
			dst = mqtt_property_set_value_str(
			    (uint8_t) src->identifier, src->value.data.data,
			    (uint32_t) src->value.data.len, true);
			break;
		case MQTTPROPERTY_TYPE_UTF_8_STRING_PAIR:
			dst = mqtt_property_set_value_strpair(
			    (uint8_t) src->identifier, src->value.data.data,
			    (uint32_t) src->value.data.len,
			    src->value.value.data,
			    (uint32_t) src->value.value.len, true);
			break;
		default:
			break;
		}

		if (dst != NULL)
			mqtt_property_append(plist, dst);
	}

	return plist;
}

static MQTTProperties
property_list_to_MQTTProperties(const property *plist)
{
	MQTTProperties props = MQTTProperties_initializer;

	if (plist == NULL)
		return props;

	/* The head node is a sentinel; actual properties start at plist->next
	 */
	const property *node = plist->next;
	while (node != NULL) {
		MQTTProperty mp;
		memset(&mp, 0, sizeof(mp));
		mp.identifier = (enum MQTTPropertyCodes) node->id;

		switch (node->data.p_type) {
		case U8:
			mp.value.byte = node->data.p_value.u8;
			break;
		case U16:
			mp.value.integer2 = node->data.p_value.u16;
			break;
		case U32:
			mp.value.integer4 = node->data.p_value.u32;
			break;
		case VARINT:
			mp.value.integer4 = node->data.p_value.varint;
			break;
		case BINARY:
			mp.value.data.data =
			    (char *) node->data.p_value.binary.buf;
			mp.value.data.len =
			    (int) node->data.p_value.binary.length;
			break;
		case STR:
			mp.value.data.data =
			    (char *) node->data.p_value.str.buf;
			mp.value.data.len =
			    (int) node->data.p_value.str.length;
			break;
		case STR_PAIR:
			mp.value.data.data =
			    (char *) node->data.p_value.strpair.key.buf;
			mp.value.data.len =
			    (int) node->data.p_value.strpair.key.length;
			mp.value.value.data =
			    (char *) node->data.p_value.strpair.value.buf;
			mp.value.value.len =
			    (int) node->data.p_value.strpair.value.length;
			break;
		default:
			node = node->next;
			continue;
		}

		MQTTProperties_add(&props, &mp);
		node = node->next;
	}

	return props;
}

/**
 * Add a new property to a property list
 * @param props the property list
 * @param prop the new property
 * @return code 0 is success
 */
int
MQTTProperties_add(MQTTProperties *props, const MQTTProperty *prop)
{
	int rc = 0, type;

	if (props == NULL) {
		rc = PAHO_MEMORY_ERROR;
		goto exit;
	}
	if ((type = MQTTProperty_getType(prop->identifier)) < 0) {
		/*StackTrace_printStack(stdout);*/
		rc = MQTT_INVALID_PROPERTY_ID;
		goto exit;
	} else if (props->array == NULL) {
		props->max_count = 10;
		props->array = malloc(sizeof(MQTTProperty) * props->max_count);
	} else if (props->count == props->max_count) {
		props->max_count += 10;
		void *newPtr = realloc(
		    props->array, sizeof(MQTTProperty) * props->max_count);
		if (newPtr == NULL) {
			free(props->array);
			props->array = NULL;
		} else {
			props->array = newPtr;
		}
	}

	if (props->array) {
		int len = 0;

		props->array[props->count++] = *prop;
		/* calculate length */
		switch (type) {
		case MQTTPROPERTY_TYPE_BYTE:
			len = 1;
			break;
		case MQTTPROPERTY_TYPE_TWO_BYTE_INTEGER:
			len = 2;
			break;
		case MQTTPROPERTY_TYPE_FOUR_BYTE_INTEGER:
			len = 4;
			break;
		case MQTTPROPERTY_TYPE_VARIABLE_BYTE_INTEGER:
			len = MQTTPacket_VBIlen(prop->value.integer4);
			break;
		case MQTTPROPERTY_TYPE_BINARY_DATA:
		case MQTTPROPERTY_TYPE_UTF_8_ENCODED_STRING:
		case MQTTPROPERTY_TYPE_UTF_8_STRING_PAIR:
			len = 2 + prop->value.data.len;
			props->array[props->count - 1].value.data.data =
			    datadup(&prop->value.data);
			if (type == MQTTPROPERTY_TYPE_UTF_8_STRING_PAIR) {
				len += 2 + prop->value.value.len;
				props->array[props->count - 1]
				    .value.value.data =
				    datadup(&prop->value.value);
			}
			break;
		}
		props->length += len + 1; /* add identifier byte */
	} else
		rc = PAHO_MEMORY_ERROR;

exit:
	return rc;
}

int
MQTTProperties_hasProperty(
    const MQTTProperties *props, enum MQTTPropertyCodes propid)
{
	int i     = 0;
	int found = 0;

	for (i = 0; props != NULL && i < props->count; ++i) {
		if (propid == props->array[i].identifier) {
			found = 1;
			break;
		}
	}
	return found;
}
