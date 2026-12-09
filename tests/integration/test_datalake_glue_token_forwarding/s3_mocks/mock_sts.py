import json
import re
import sys
from datetime import datetime, timedelta, timezone
from urllib.parse import parse_qs

from bottle import request, response, route, run

# `AssumeRoleWithWebIdentity` requests, one per user session.
recorded = []
# `AssumeRole` requests, made by ClickHouse itself (the service identity) and signed with its base credentials.
recorded_assume_role = []

MINIO_ACCESS_KEY = "minio"
MINIO_SECRET_KEY = "ClickHouse_Minio_P@ssw0rd"


@route("/")
def ping():
    response.content_type = "text/plain"
    response.set_header("Content-Length", 2)
    return "OK"


@route("/_requests")
def list_requests():
    response.content_type = "application/json"
    return json.dumps(recorded)


@route("/_assume_role_requests")
def list_assume_role_requests():
    response.content_type = "application/json"
    return json.dumps(recorded_assume_role)


@route("/_reset")
def reset():
    recorded.clear()
    recorded_assume_role.clear()
    response.content_type = "text/plain"
    return "OK"


def signer_access_key():
    match = re.search(r"Credential=([^/]+)/", request.headers.get("Authorization", ""))
    return match.group(1) if match else ""


@route("/", method="POST")
def sts():
    # `AssumeRoleWithWebIdentity` sends its parameters in the request body, whereas ClickHouse sends `AssumeRole`
    # (made with the base credentials of the database) with them in the query string, so read both.
    params = {key: values[0] for key, values in parse_qs(request.query_string).items()}
    params.update({key: values[0] for key, values in parse_qs(request.body.read().decode()).items()})

    # The action is not necessarily sent as a parameter: only a web identity request carries a token.
    action = params.get("Action") or ("AssumeRoleWithWebIdentity" if "WebIdentityToken" in params else "AssumeRole")

    expiration = datetime.now(timezone.utc) + timedelta(hours=1)
    expiration_str = expiration.strftime("%Y-%m-%dT%H:%M:%SZ")

    # The credentials are the ones of the test MinIO, so that the caller can use them to reach the warehouse bucket.
    credentials = f"""
        <Credentials>
            <AccessKeyId>{MINIO_ACCESS_KEY}</AccessKeyId>
            <SecretAccessKey>{MINIO_SECRET_KEY}</SecretAccessKey>
            <Expiration>{expiration_str}</Expiration>
        </Credentials>
    """

    if action == "AssumeRole":
        recorded_assume_role.append(
            {
                "role_arn": params.get("RoleArn", ""),
                "role_session_name": params.get("RoleSessionName", ""),
                "signer_access_key": signer_access_key(),
            }
        )
        if params.get("RoleSessionName") == "rejected":
            response.status = 403
            response.content_type = "text/xml"
            return """
                <ErrorResponse xmlns="https://sts.amazonaws.com/doc/2011-06-15/">
                    <Error>
                        <Type>Sender</Type>
                        <Code>AccessDenied</Code>
                        <Message>Not authorized to perform sts:AssumeRole</Message>
                    </Error>
                </ErrorResponse>
            """
        response.content_type = "text/xml"
        return f"""
            <AssumeRoleResponse xmlns="https://sts.amazonaws.com/doc/2011-06-15/">
                <AssumeRoleResult>{credentials}</AssumeRoleResult>
            </AssumeRoleResponse>
        """

    recorded.append(
        {
            "role_arn": params.get("RoleArn", ""),
            "role_session_name": params.get("RoleSessionName", ""),
            "web_identity_token": params.get("WebIdentityToken", ""),
        }
    )

    if params.get("RoleSessionName") == "rejected":
        response.status = 403
        response.content_type = "text/xml"
        return """
            <ErrorResponse xmlns="https://sts.amazonaws.com/doc/2011-06-15/">
                <Error>
                    <Type>Sender</Type>
                    <Code>InvalidIdentityToken</Code>
                    <Message>Incorrect token audience</Message>
                </Error>
            </ErrorResponse>
        """

    return f"""
        <AssumeRoleWithWebIdentityResponse xmlns="https://sts.amazonaws.com/doc/2011-06-15/">
            <AssumeRoleWithWebIdentityResult>{credentials}</AssumeRoleWithWebIdentityResult>
        </AssumeRoleWithWebIdentityResponse>
    """


run(host="0.0.0.0", port=int(sys.argv[1]))
